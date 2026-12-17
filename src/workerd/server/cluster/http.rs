// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The bucket's HTTP client: hyper's pooled HTTP/1.1 client over TCP, with
//! rustls and the platform's roots for `https` endpoints.

use std::future::Future;
use std::future::poll_fn;
use std::io;
use std::io::Read;
use std::io::Write;
use std::path::Path;
use std::path::PathBuf;
use std::pin::Pin;
use std::sync::Arc;
use std::task::Context;
use std::task::Poll;
use std::time::Duration;

use http::Uri;
use http_body::Body as _;
use http_body::Frame;
use hyper::body::Incoming;
use hyper_util::client::legacy;
use hyper_util::client::legacy::connect::Connected;
use hyper_util::client::legacy::connect::Connection;
use hyper_util::rt::TokioExecutor;
use hyper_util::rt::TokioIo;
use rustls::ClientConfig;
use rustls::pki_types::ServerName;
use rustls_platform_verifier::ConfigVerifierExt;
use tokio::io::AsyncRead;
use tokio::io::AsyncWrite;
use tokio::io::ReadBuf;
use tokio::net::TcpStream;
use tokio_rustls::TlsConnector;
use tokio_rustls::client::TlsStream;

/// A bucket response: the parts the bucket clients read, and every header
/// for the calls that read more.
#[derive(Default)]
pub struct HttpResponse {
    pub status: u16,
    pub etag: String,
    /// The `x-goog-generation` header: an object's version on Cloud Storage.
    pub generation: String,
    /// The `Date` header, the bucket's clock.
    pub date: String,
    /// The `Metadata-Flavor` header, which Google's metadata server sets to
    /// `Google`.
    pub metadata_flavor: String,
    pub headers: http::HeaderMap,
    /// Empty when a 2xx body went to a file or is left to read (`stream`).
    pub body: Vec<u8>,
    /// The 2xx body `Http::open` left to read.
    pub stream: Option<Chunks>,
}

/// Why a request has no response.
#[derive(Debug)]
pub struct HttpError {
    pub message: String,
    pub failure: Failure,
}

/// How a request without a response failed, as sending it again goes.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Failure {
    /// Its connection failed before the request was handed to it: a new
    /// connection that closed before it was ready, or one that hyper found
    /// closed and handed the request back from unwritten. hyper-util sends
    /// such a request again by itself only on a pooled connection. None of
    /// it left this process.
    Unsent,
    /// Its connection failed after hyper's dispatcher took the request,
    /// before the answer's head came: writing it, reading the answer, or
    /// parsing it. hyper cannot tell how much of the request reached the
    /// server, which may have read none of it, or all of it and applied it.
    /// A server closing an idle pooled connection as a request goes out on
    /// it fails the request this way, before reading any of it.
    Lost,
    /// Anything else: no connection to the server, a timeout, a body this
    /// end could not read or write, an answer's body cut short.
    Other,
}

impl From<String> for HttpError {
    fn from(message: String) -> Self {
        Self {
            message,
            failure: Failure::Other,
        }
    }
}

impl std::fmt::Display for HttpError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(&self.message)
    }
}

/// A body read chunk by chunk as the caller asks for them.
pub type Chunks = Pin<Box<dyn futures::Stream<Item = Result<bytes::Bytes, String>> + Send>>;

/// What a request sends: bytes, or a file read in chunks on the blocking
/// pool.
#[derive(Clone)]
pub enum Payload {
    Bytes(bytes::Bytes),
    File(PathBuf),
}

/// The chunks a file is sent and received in.
const CHUNK: usize = 256 << 10;
/// The most of a response body held in memory rather than written to a file.
pub const MAX_BODY: usize = 16 << 20;

/// Error text for a response body larger than [`MAX_BODY`].
pub const TOO_LARGE: &str = "response body too large";

/// Clones share the connection pool.
#[derive(Clone)]
pub struct Http {
    client: legacy::Client<Connector, Body>,
}

impl Http {
    pub fn new() -> Result<Self, rustls::Error> {
        let tls = Arc::new(ClientConfig::with_platform_verifier()?);
        let client = legacy::Client::builder(TokioExecutor::new()).build(Connector(tls));
        Ok(Self { client })
    }

    /// `headers` alternates names and values. A 2xx body goes to the file
    /// `to`, if any. `head` bounds the wait for the response's head, which
    /// includes sending the body; `idle`, each wait for the body's next
    /// chunk.
    pub async fn send(
        &self,
        method: String,
        url: String,
        headers: Vec<String>,
        payload: Payload,
        to: Option<&Path>,
        (head, idle): (Duration, Duration),
    ) -> Result<HttpResponse, HttpError> {
        let response = self.request(method, url, headers, payload, head).await?;
        collect(response, to, idle).await
    }

    /// As `send`, but a 2xx body is left to read (`HttpResponse::stream`),
    /// however large; `idle` bounds each wait for its next chunk. Any other
    /// body is read as `send` reads it.
    pub async fn open(
        &self,
        method: String,
        url: String,
        headers: Vec<String>,
        payload: Payload,
        (head, idle): (Duration, Duration),
    ) -> Result<HttpResponse, HttpError> {
        let response = self.request(method, url, headers, payload, head).await?;
        if !response.status().is_success() {
            return collect(response, None, idle).await;
        }
        let (parts, incoming) = response.into_parts();
        Ok(HttpResponse {
            stream: Some(chunks(incoming, idle)),
            ..head_of(parts.status.as_u16(), parts.headers)
        })
    }

    /// Sends the request and waits up to `head` for the response's head.
    async fn request(
        &self,
        method: String,
        url: String,
        headers: Vec<String>,
        payload: Payload,
        head: Duration,
    ) -> Result<http::Response<Incoming>, HttpError> {
        let mut request = http::Request::builder().method(method.as_str()).uri(url);
        for pair in headers.chunks(2) {
            request = request.header(&pair[0], &pair[1]);
        }
        let body = match payload {
            Payload::Bytes(bytes) => Body::Bytes(Some(bytes)),
            Payload::File(path) => Body::file(&path).map_err(|e| e.to_string())?,
        };
        let request = request.body(body).map_err(|e| e.to_string())?;
        let response = tokio::time::timeout(head, self.client.request(request))
            .await
            .map_err(|_| "timed out".to_owned())?;
        response.map_err(|e| HttpError {
            message: describe(&e),
            failure: failure(&e),
        })
    }
}

/// How `error` failed its request (`Failure`). A connection's failure has
/// hyper's own error as its source: of the connection's I/O, of an answer
/// cut short or one that does not parse. A `Connect` error's source is the
/// connector's, and a failure of the request's own body is hyper's user
/// error. Once a pooled connection took the request, the error carries the
/// connection's info, which one of a new connection that never got ready
/// does not; hyper's error is a cancellation when it handed the request
/// back unwritten.
fn failure(error: &legacy::Error) -> Failure {
    let source = std::error::Error::source(error);
    let hyper = source.and_then(|source| source.downcast_ref::<hyper::Error>());
    match hyper {
        Some(hyper) if !error.is_connect() && !hyper.is_user() => {
            if error.connect_info().is_none() || hyper.is_canceled() {
                Failure::Unsent
            } else {
                Failure::Lost
            }
        }
        _ => Failure::Other,
    }
}

/// `error` and each of its sources: hyper-util's own text names only the
/// error's kind.
fn describe(error: &dyn std::error::Error) -> String {
    let mut text = error.to_string();
    let mut source = error.source();
    while let Some(error) = source {
        text = format!("{text}: {error}");
        source = error.source();
    }
    text
}

/// A response without its body.
fn head_of(status: u16, headers: http::HeaderMap) -> HttpResponse {
    let header = |name| {
        let value = headers.get(name);
        value.and_then(|v| v.to_str().ok()).unwrap_or("").to_owned()
    };
    HttpResponse {
        status,
        etag: header("etag"),
        generation: header("x-goog-generation"),
        date: header("date"),
        metadata_flavor: header("metadata-flavor"),
        headers,
        body: Vec::new(),
        stream: None,
    }
}

/// Runs a short blocking filesystem call on Tokio's blocking pool, mapping join and I/O errors.
async fn blocking_io<T: Send + 'static>(
    f: impl FnOnce() -> io::Result<T> + Send + 'static,
) -> Result<T, HttpError> {
    tokio::task::spawn_blocking(f)
        .await
        .map_err(|e| e.to_string())?
        .map_err(|e| e.to_string().into())
}

/// `response` with its body read, to the file `to` if 2xx and given.
async fn collect(
    response: http::Response<Incoming>,
    to: Option<&Path>,
    idle: Duration,
) -> Result<HttpResponse, HttpError> {
    let (parts, mut incoming) = response.into_parts();
    let mut response = head_of(parts.status.as_u16(), parts.headers);
    let to = to
        .filter(|_| (200..300).contains(&response.status))
        .map(Path::to_owned);
    // Avoid pinning a blocking thread across network reads: create the file upfront and flush
    // buffered chunks on short blocking calls so downloads cannot starve or deadlock a small
    // blocking pool (e.g. against concurrent DNS lookups).
    let mut writer = match to {
        Some(path) => Some((
            blocking_io(move || std::fs::File::create(path)).await?,
            Vec::with_capacity(CHUNK),
        )),
        None => None,
    };
    let body = &mut response.body;
    loop {
        let frame = poll_fn(|cx| Pin::new(&mut incoming).poll_frame(cx));
        let frame = tokio::time::timeout(idle, frame)
            .await
            .map_err(|_| "timed out reading the body".to_owned())?;
        let Some(frame) = frame else { break };
        let chunk = frame
            .map_err(|e| e.to_string())?
            .into_data()
            .unwrap_or_default();
        if let Some((mut file, mut buf)) = writer.take() {
            buf.extend_from_slice(&chunk);
            if buf.len() >= CHUNK {
                writer = Some(
                    blocking_io(move || {
                        file.write_all(&buf)?;
                        buf.clear();
                        Ok((file, buf))
                    })
                    .await?,
                );
            } else {
                writer = Some((file, buf));
            }
        } else {
            // Records, listings, deployments and errors: an endpoint sending more is broken.
            if body.len() + chunk.len() > MAX_BODY {
                return Err(TOO_LARGE.to_owned().into());
            }
            body.extend(chunk);
        }
    }
    if let Some((mut file, buf)) = writer
        && !buf.is_empty()
    {
        blocking_io(move || file.write_all(&buf)).await?;
    }
    Ok(response)
}

/// `incoming`'s data as `Chunks`, each wait for the next bounded by `idle`.
/// The stream ends after an error.
fn chunks(incoming: Incoming, idle: Duration) -> Chunks {
    let chunks = futures::stream::unfold(Some(incoming), move |incoming| async move {
        let mut incoming = incoming?;
        loop {
            let frame = poll_fn(|cx| Pin::new(&mut incoming).poll_frame(cx));
            let error = match tokio::time::timeout(idle, frame).await {
                Err(_) => "timed out reading the body".to_owned(),
                Ok(None) => return None,
                Ok(Some(Err(e))) => e.to_string(),
                Ok(Some(Ok(frame))) => match frame.into_data() {
                    Ok(data) => return Some((Ok(data), Some(incoming))),
                    // Trailers, which carry no data.
                    Err(_) => continue,
                },
            };
            return Some((Err(error), None));
        }
    });
    Box::pin(chunks)
}

tokio::task_local! {
    /// What `prompt` set: the bound, and what it may send twice.
    static ATTEMPT: (Duration, &'static [Repeat]);
}

/// What a request sent twice may be, as `prompt` names it. Two copies of
/// one request may both take effect, in either order, or one may take
/// effect after the other answered: each kind but `Read` is safe only by
/// what the caller does with it.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Repeat {
    /// A GET or a HEAD: a read or a listing, which changes nothing.
    Read,
    /// A DELETE, safe only where no key the calls delete is written again:
    /// a late copy then deletes nothing written since.
    Delete,
    /// A PUT with a precondition, of which at most one copy lands. The
    /// bucket client reports a refusal of one sent twice as of unknown
    /// outcome (`Attempt::sent_twice`, `Error::OutcomeUnknown`). Safe only
    /// where the caller's answer to that holds when the other copy lands
    /// later still, as a renewal's reread does. `Bucket::put_if_settled`
    /// writes again while the read back finds the guarded version, which
    /// settles most such writes, but can still answer unknown with a copy
    /// yet to land; its caller's answer to that must hold the same way.
    GuardedWrite,
}

/// Runs `calls` with each bucket request they make that is of a kind in
/// `repeat` sent once more when it has not answered within `attempt`, the
/// first copy kept in flight: a bucket's slow answers are single requests,
/// and the same request sent again answers in its usual time, but a slow
/// bucket answers every request late, the copy sent first soonest. The
/// caller's deadline bounds the whole. A pause between retries of a refused
/// request is not part of any request's wait.
///
/// The copy that loses is dropped, and its connection closes, never to be
/// reused: the client speaks only HTTP/1.1, and hyper closes a connection
/// whose request's caller is gone rather than return it to the pool. The
/// dropped copy may still take effect, before or after the other.
pub async fn prompt<F: Future>(
    attempt: Duration,
    repeat: &'static [Repeat],
    calls: F,
) -> F::Output {
    ATTEMPT.scope((attempt, repeat), calls).await
}

/// A request, as `attempt` judges it.
pub struct Call<'a> {
    pub method: &'a str,
    /// A write with a precondition.
    pub guarded: bool,
    pub body: &'a Payload,
    /// Where the answer's body goes instead of memory.
    pub to: Option<&'a Path>,
    /// Whether a 2xx answer's body is left to read (`Http::open`). Only the
    /// wait for the head is bounded and sent again: a copy that answers
    /// streams the body alone.
    pub stream: bool,
}

/// The largest body a request sent again may have: a larger one's own bound
/// grows with its size, which `prompt`'s does not.
const REPEATABLE_BODY: usize = 1 << 20;

impl Call<'_> {
    /// The kind of request this is if it could be sent twice: one with a
    /// small body in memory and its answer kept in memory, other than an
    /// unguarded write. Anything else goes once, whatever `prompt` names.
    pub fn repeat(&self) -> Option<Repeat> {
        let small = matches!(self.body, Payload::Bytes(bytes) if bytes.len() < REPEATABLE_BODY);
        if !small || self.to.is_some() {
            return None;
        }
        match self.method {
            "GET" | "HEAD" => Some(Repeat::Read),
            "DELETE" => Some(Repeat::Delete),
            "PUT" if self.guarded => Some(Repeat::GuardedWrite),
            _ => None,
        }
    }
}

/// What `attempt` answered.
pub struct Attempt<T> {
    pub answer: T,
    /// Whether the request went twice. The copy `answer` is not of may have
    /// taken effect before it, or may yet, its own answer dropped: a guarded
    /// write refused may have been refused against that copy's write.
    pub sent_twice: bool,
}

/// `call`, sent with `send`, and once more if `prompt` bounds it, names its
/// kind, and it has not answered in time. The first answer that `settles`
/// is the call's. An answer that does not (an error, or a status the
/// caller would rather the other copy's answer replaced) waits up to one
/// more bound for the other copy's; when neither settles, the first answer
/// that is not an error is the call's. `what` names it in the log.
pub async fn attempt<T, E, F: Future<Output = Result<T, E>>>(
    call: &Call<'_>,
    what: impl FnOnce() -> String,
    settles: impl Fn(&T) -> bool,
    mut send: impl FnMut() -> F,
) -> Attempt<Result<T, E>> {
    let once = |answer| Attempt {
        answer,
        sent_twice: false,
    };
    let twice = |answer| Attempt {
        answer,
        sent_twice: true,
    };
    let scope = ATTEMPT.try_with(|scope| *scope).ok();
    let bound = scope.and_then(|(bound, repeat)| {
        call.repeat()
            .filter(|kind| repeat.contains(kind))
            .map(|_| bound)
    });
    let Some(bound) = bound else {
        return once(send().await);
    };
    let first = send();
    tokio::pin!(first);
    if let Ok(answer) = tokio::time::timeout(bound, &mut first).await {
        return once(answer);
    }
    tracing::warn!(
        "cluster: {} had no answer in {} ms; sending it again",
        what(),
        bound.as_millis()
    );
    let second = send();
    tokio::pin!(second);
    let (answer, other) = match futures::future::select(first, second).await {
        futures::future::Either::Left(answered) | futures::future::Either::Right(answered) => {
            answered
        }
    };
    if answer.as_ref().is_ok_and(&settles) {
        return twice(answer);
    }
    twice(match tokio::time::timeout(bound, other).await {
        Ok(later) if answer.is_err() || later.as_ref().is_ok_and(&settles) => later,
        _ => answer,
    })
}

/// A request body: bytes in one piece, or a file read on demand in chunks via
/// short blocking calls (never holding a blocking thread across DNS, connect,
/// or socket backpressure). Either way its exact size is known, which S3 needs.
enum Body {
    Bytes(Option<bytes::Bytes>),
    File { state: FileBodyState, size: u64 },
}

enum FileBodyState {
    Idle(std::fs::File),
    Reading(tokio::task::JoinHandle<(std::fs::File, io::Result<bytes::Bytes>)>),
    Done,
}

impl Body {
    fn file(path: &Path) -> io::Result<Self> {
        let file = std::fs::File::open(path)?;
        let size = file.metadata()?.len();
        Ok(Self::File {
            state: FileBodyState::Idle(file),
            size,
        })
    }
}

impl http_body::Body for Body {
    type Data = bytes::Bytes;
    type Error = io::Error;

    fn poll_frame(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
    ) -> Poll<Option<Result<Frame<Self::Data>, Self::Error>>> {
        match self.get_mut() {
            Self::Bytes(bytes) => Poll::Ready(bytes.take().map(|data| Ok(Frame::data(data)))),
            Self::File { state, .. } => loop {
                match std::mem::replace(state, FileBodyState::Done) {
                    FileBodyState::Idle(mut file) => {
                        let handle = tokio::task::spawn_blocking(move || {
                            let mut chunk = vec![0; CHUNK];
                            let result = match file.read(&mut chunk) {
                                Ok(n) => {
                                    chunk.truncate(n);
                                    Ok(chunk.into())
                                }
                                Err(e) => Err(e),
                            };
                            (file, result)
                        });
                        *state = FileBodyState::Reading(handle);
                    }
                    FileBodyState::Reading(mut handle) => match Pin::new(&mut handle).poll(cx) {
                        Poll::Pending => {
                            *state = FileBodyState::Reading(handle);
                            return Poll::Pending;
                        }
                        Poll::Ready(Ok((file, Ok(chunk)))) => {
                            if chunk.is_empty() {
                                return Poll::Ready(None);
                            }
                            *state = FileBodyState::Idle(file);
                            return Poll::Ready(Some(Ok(Frame::data(chunk))));
                        }
                        Poll::Ready(Ok((_, Err(e)))) => return Poll::Ready(Some(Err(e))),
                        Poll::Ready(Err(e)) => return Poll::Ready(Some(Err(io::Error::other(e)))),
                    },
                    FileBodyState::Done => return Poll::Ready(None),
                }
            },
        }
    }

    fn size_hint(&self) -> http_body::SizeHint {
        match self {
            Self::Bytes(bytes) => {
                http_body::SizeHint::with_exact(bytes.as_ref().map_or(0, |b| b.len() as u64))
            }
            Self::File { size, .. } => http_body::SizeHint::with_exact(*size),
        }
    }
}

#[derive(Clone)]
struct Connector(Arc<ClientConfig>);

impl tower_service::Service<Uri> for Connector {
    type Response = TokioIo<Stream>;
    type Error = io::Error;
    type Future = Pin<Box<dyn Future<Output = io::Result<Self::Response>> + Send>>;

    fn poll_ready(&mut self, _: &mut Context<'_>) -> Poll<io::Result<()>> {
        Poll::Ready(Ok(()))
    }

    fn call(&mut self, uri: Uri) -> Self::Future {
        let tls = self.0.clone();
        Box::pin(async move {
            let invalid = || io::Error::new(io::ErrorKind::InvalidInput, uri.to_string());
            let host = uri.host().ok_or_else(invalid)?.to_owned();
            let https = uri.scheme_str() == Some("https");
            let port = uri.port_u16().unwrap_or(if https { 443 } else { 80 });
            #[cfg(test)]
            if let Some(stream) = crate::fake_http::connect(&format!("{host}:{port}")) {
                return Ok(TokioIo::new(Stream::Memory(stream)));
            }
            // A URI's IPv6 address is in brackets, which neither the
            // resolver nor `ServerName` takes.
            let host = host
                .strip_prefix('[')
                .and_then(|h| h.strip_suffix(']'))
                .map_or_else(|| host.clone(), str::to_owned);
            let tcp = TcpStream::connect((host.as_str(), port)).await?;
            tcp.set_nodelay(true)?;
            if !https {
                return Ok(TokioIo::new(Stream::Tcp(tcp)));
            }
            let name = ServerName::try_from(host).map_err(|_| invalid())?;
            let tls = TlsConnector::from(tls).connect(name, tcp).await?;
            Ok(TokioIo::new(Stream::Tls(Box::new(tls))))
        })
    }
}

enum Stream {
    Tcp(TcpStream),
    Tls(Box<TlsStream<TcpStream>>),
    /// To a test's `fake_http::Server`.
    #[cfg(test)]
    Memory(tokio::io::DuplexStream),
}

impl Connection for Stream {
    fn connected(&self) -> Connected {
        Connected::new()
    }
}

impl AsyncRead for Stream {
    fn poll_read(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &mut ReadBuf<'_>,
    ) -> Poll<io::Result<()>> {
        match self.get_mut() {
            Self::Tcp(s) => Pin::new(s).poll_read(cx, buf),
            Self::Tls(s) => Pin::new(s).poll_read(cx, buf),
            #[cfg(test)]
            Self::Memory(s) => Pin::new(s).poll_read(cx, buf),
        }
    }
}

impl AsyncWrite for Stream {
    fn poll_write(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &[u8],
    ) -> Poll<io::Result<usize>> {
        match self.get_mut() {
            Self::Tcp(s) => Pin::new(s).poll_write(cx, buf),
            Self::Tls(s) => Pin::new(s).poll_write(cx, buf),
            #[cfg(test)]
            Self::Memory(s) => Pin::new(s).poll_write(cx, buf),
        }
    }

    fn poll_flush(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<io::Result<()>> {
        match self.get_mut() {
            Self::Tcp(s) => Pin::new(s).poll_flush(cx),
            Self::Tls(s) => Pin::new(s).poll_flush(cx),
            #[cfg(test)]
            Self::Memory(s) => Pin::new(s).poll_flush(cx),
        }
    }

    fn poll_shutdown(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<io::Result<()>> {
        match self.get_mut() {
            Self::Tcp(s) => Pin::new(s).poll_shutdown(cx),
            Self::Tls(s) => Pin::new(s).poll_shutdown(cx),
            #[cfg(test)]
            Self::Memory(s) => Pin::new(s).poll_shutdown(cx),
        }
    }
}

/// `localhost` or a loopback IP address, IPv6 in brackets.
pub fn is_loopback(host: &str) -> bool {
    let bare = host.strip_prefix('[').and_then(|h| h.strip_suffix(']'));
    host.eq_ignore_ascii_case("localhost")
        || bare
            .unwrap_or(host)
            .parse::<std::net::IpAddr>()
            .is_ok_and(|ip| ip.is_loopback())
}

/// Refuses the URL `text`, which `what` names, that a credential would
/// reach in the clear: one that is not `https`, unless it is `http` to a
/// loopback address or to one of `hosts`, which `hosts_named` names for
/// the error; and one that is not absolute or holds a user name or
/// password. A query is kept, as a token endpoint may take one. The error
/// starts with `what` and the URL, unless it may hold a password.
pub fn check_credential_url(
    what: &str,
    text: &str,
    hosts: &[&str],
    hosts_named: &str,
) -> std::result::Result<(), String> {
    let shown = if text.contains('@') {
        format!("{what} (a URL with a user name or password)")
    } else {
        format!("{what} {text:?}")
    };
    let uri = absolute_url(text, &shown)?;
    let host = uri.host().unwrap_or("");
    match uri.scheme_str() {
        Some("https") => Ok(()),
        Some("http") if is_loopback(host) || hosts.contains(&host) => Ok(()),
        _ => Err(format!(
            "{shown} must be https, or http on a loopback address{hosts_named}"
        )),
    }
}

/// A storage endpoint `text` as an absolute `http` or `https` URL, as this
/// client reads it (`http::Uri`).
///
/// Refuses one with a user name or password, a query or a fragment, which
/// no endpoint needs. The error starts with the URL, unless it may hold a
/// secret: a password, or a query, such as a SAS's `sig`.
pub fn parse_endpoint(text: &str) -> std::result::Result<http::Uri, String> {
    let shown = if text.contains(['@', '?', '#']) {
        "(a URL with a user name, a password, a query or a fragment)".to_owned()
    } else {
        format!("{text:?}")
    };
    let refused = || Err(format!("{shown} must not hold a query or a fragment"));
    if text.contains('#') {
        return refused();
    }
    let uri = absolute_url(text, &shown)?;
    if uri.query().is_some() {
        return refused();
    }
    // The client would send any other scheme as plain HTTP.
    if !matches!(uri.scheme_str(), Some("http" | "https")) {
        return Err(format!("{shown} is not an http or https URL"));
    }
    Ok(uri)
}

/// `text` as an absolute URL without a user name or password, as this
/// client reads it (`http::Uri`); `shown` names it in the error.
fn absolute_url(text: &str, shown: &str) -> std::result::Result<http::Uri, String> {
    let refuse = |why: &str| Err(format!("{shown} {why}"));
    let Ok(uri) = text.parse::<http::Uri>() else {
        return refuse("is not an absolute URL");
    };
    let (Some(_), Some(authority)) = (uri.scheme_str(), uri.authority()) else {
        return refuse("is not an absolute URL");
    };
    if authority.as_str().contains('@') {
        return refuse("must not hold a user name or password");
    }
    Ok(uri)
}

#[cfg(test)]
#[path = "http-test.rs"]
mod tests;
