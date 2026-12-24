//! HTTP message bodies in both directions, and header conversion.
//!
//! Headers hyper received are written directly into a C++-allocated arena that `kj::HttpHeaders`
//! owns and points into, with no intermediate copy. Headers kj sends are copied, since kj may
//! free them once the call returns and hyper writes them later. Either way they are written as kj writes them. kj headers reach
//! hyper through `for_each_header` into a [`Head`], in the order `kj::HttpHeaders::forEach` yields:
//! the header table's first, in the table's order and spelling, then the rest as added. The
//! connection-level headers are the protocol's, not the application's, as under kj's
//! `connectionHeaders` ([`Head::claim`]), and [`Head`] always sets the framing
//! (`Content-Length` / `Transfer-Encoding: chunked`) and `Connection: close` (a drain, a
//! failure's answer, a refused CONNECT) itself, at kj's position, so hyper finds them and appends
//! none of its own. To get a header written ahead of the unknown ones with a fixed spelling, put
//! it in the `kj::HttpHeaderTable`.
//!
//! Where this differs from kj: a header's repeated values are written together
//! (`http::HeaderMap` groups them; kj writes each where it was added, a second `Set-Cookie` after
//! the table's headers), a GET or HEAD request whose body length is unknown is sent without a
//! body (hyper's rule) where kj would chunk it, a response to HEAD never says
//! `Transfer-Encoding`, and hyper closes a connection, saying so after the other headers, when
//! the request asked it to (`Connection: close`, HTTP/1.0 without keep-alive, which it also
//! answers as HTTP/1.0 and never chunked); kj kept those open. hyper's headers come back packed
//! ([`HeaderBlock`]) and C++ checks the block's bounds before building `kj::HttpHeaders`.

use std::cell::Cell;
use std::cell::RefCell;
use std::error::Error;
use std::fmt;
use std::future::Future;
use std::future::pending;
use std::future::poll_fn;
use std::pin::Pin;
use std::rc::Rc;
use std::task::Context;
use std::task::Poll;

use bytes::Buf;
use bytes::Bytes;
use bytes::BytesMut;
use cxx::KjError;
use cxx::KjExceptionType;
use futures::FutureExt;
use http::header;
use http_body::Body;
use http_body::Frame;
use http_body::SizeHint;
use hyper::body::Incoming;
use hyper::ext::HeaderCaseMap;
use tokio::io::ReadBuf;
use tokio::sync::mpsc;
use tokio::sync::oneshot;

use crate::Result;
use crate::ffi::Borrowing;
use crate::ffi::HttpHeaderTable;
use crate::ffi::HttpHeaders;
use crate::ffi::empty_headers;
use crate::ffi::for_each_header;
use crate::ffi::headers_from_arena;

struct BodyState {
    body: RefCell<Option<Incoming>>,
    buffered: RefCell<Bytes>,
}

/// An incoming body as a `kj::AsyncInputStream`. Each read owns a share of the body, which is
/// borrowed only inside a poll, so `tryGetLength()` may be called while a read waits.
pub struct RustBody(Rc<BodyState>);

impl RustBody {
    pub fn new(body: Incoming) -> Self {
        Self(Rc::new(BodyState {
            body: RefCell::new(Some(body)),
            buffered: RefCell::new(Bytes::new()),
        }))
    }

    /// kj's `tryRead`: reads until `min_bytes` or the body's end.
    pub fn read<'b>(
        &self,
        mut buf: ReadBuf<'b>,
        min_bytes: usize,
    ) -> impl Future<Output = Result<usize>> + use<'b> {
        let state = self.0.clone();
        let min_bytes = min_bytes.min(buf.capacity());
        poll_fn(move |cx| {
            let mut buffered = state.buffered.borrow_mut();
            let mut body = state.body.borrow_mut();
            loop {
                let n = buffered.len().min(buf.remaining());
                buf.put_slice(&buffered[..n]);
                buffered.advance(n);
                if buf.filled().len() >= min_bytes {
                    return Poll::Ready(Ok(buf.filled().len()));
                }
                let Some(incoming) = body.as_mut() else {
                    return Poll::Ready(Ok(buf.filled().len()));
                };
                match std::task::ready!(Pin::new(incoming).poll_frame(cx)) {
                    Some(Ok(frame)) => {
                        if let Ok(data) = frame.into_data() {
                            *buffered = data;
                        }
                    }
                    Some(Err(e)) => {
                        return Poll::Ready(Err(KjError::new(
                            KjExceptionType::Disconnected,
                            format!("HTTP body: {e}"),
                        )));
                    }
                    None => *body = None,
                }
            }
        })
    }

    #[must_use]
    pub fn length(&self) -> Option<u64> {
        let hint = self
            .0
            .body
            .borrow()
            .as_ref()
            .map_or_else(SizeHint::new, Body::size_hint);
        hint.exact()
            .map(|n| n + self.0.buffered.borrow().len() as u64)
    }
}

/// A `kj::AsyncOutputStream` feeding an outgoing hyper body. Dropping it ends the body, unless
/// [`BodySink::abort`] failed it first.
pub struct BodySink {
    /// `None` for a body that is discarded (a response to HEAD).
    tx: Option<mpsc::Sender<Bytes>>,
    /// `None` for a body that is discarded.
    abort: Option<BodyAbort>,
    /// Bytes still to be written, for a body of declared length. A `Cell`: kj writes through
    /// `&self`, as `whenWriteDisconnected()` may be awaited alongside a write.
    remaining: Cell<Option<u64>>,
}

impl BodySink {
    /// A sink whose writes are accepted and dropped, as kj's for a response to HEAD.
    #[must_use]
    pub fn discarding() -> Self {
        Self {
            tx: None,
            abort: None,
            remaining: Cell::new(None),
        }
    }

    /// Fails the body rather than letting its drop end it: kj's `abortWrite()`, which a pump
    /// whose source failed calls before it drops the stream. The failure of the call that wrote
    /// the body would come too late, as hyper may poll the body between the drop and the
    /// failure.
    pub fn abort(&self) {
        if let Some(abort) = &self.abort {
            abort.abort();
        }
    }

    /// Queues `data`; resolves once the body has room for more. A write beyond the declared
    /// length fails before any of it is queued, as kj's does.
    pub fn write(&self, data: &[u8]) -> impl Future<Output = Result<()>> + use<> {
        let queued = match (&self.tx, self.remaining.get()) {
            (None, _) => Ok(None),
            (Some(_), Some(remaining)) if data.len() as u64 > remaining => Err(KjError::new(
                KjExceptionType::Failed,
                "overwrote Content-Length".to_owned(),
            )),
            (Some(tx), remaining) => {
                self.remaining.set(remaining.map(|r| r - data.len() as u64));
                Ok(Some((tx.clone(), Bytes::copy_from_slice(data))))
            }
        };
        async move {
            let Some((tx, data)) = queued? else {
                return Ok(());
            };
            if data.is_empty() {
                return Ok(());
            }
            tx.send(data).await.map_err(|_| {
                KjError::new(
                    KjExceptionType::Disconnected,
                    "HTTP body: the peer went away".to_owned(),
                )
            })
        }
    }

    pub fn when_write_disconnected(&self) -> impl Future<Output = ()> + use<> {
        let tx = self.tx.clone();
        async move {
            match tx {
                Some(tx) => tx.closed().await,
                None => pending().await,
            }
        }
    }
}

/// Ends a [`ChannelBody`] with an error, so hyper drops the connection instead of framing what
/// was written as a complete message. Its clones share the one abort, the first to abort wins,
/// and dropping all of them unused has no effect.
#[derive(Clone)]
pub struct BodyAbort(Rc<Cell<Option<oneshot::Sender<()>>>>);

impl BodyAbort {
    pub fn abort(&self) {
        if let Some(sender) = self.0.take() {
            let _ = sender.send(());
        }
    }
}

/// The outgoing body a [`BodySink`] feeds.
pub struct ChannelBody {
    rx: Option<mpsc::Receiver<Bytes>>,
    abort: Option<oneshot::Receiver<()>>,
    length: Option<u64>,
}

impl ChannelBody {
    #[must_use]
    pub fn empty() -> Self {
        Self {
            rx: None,
            abort: None,
            length: Some(0),
        }
    }

    /// A body of exactly `data`.
    #[must_use]
    pub fn full(data: Bytes) -> Self {
        let length = Some(data.len() as u64);
        let (tx, rx) = mpsc::channel(1);
        // A fresh channel has room for the one chunk.
        let _ = tx.try_send(data);
        Self {
            rx: Some(rx),
            abort: None,
            length,
        }
    }

    /// A body with the same framing as this one but no data in it. A request whose body put
    /// nothing on the wire is sent again with it.
    #[must_use]
    pub fn ended(&self) -> Self {
        Self {
            // A channel whose sender is already gone: the body ends on its first poll.
            rx: self.rx.as_ref().map(|_| mpsc::channel(1).1),
            abort: None,
            length: self.length,
        }
    }
}

/// A body, the sink that feeds it, and the handle that fails it; `length` is the declared size,
/// if known.
#[must_use]
pub fn channel(length: Option<u64>) -> (BodySink, BodyAbort, ChannelBody) {
    let (tx, rx) = mpsc::channel(1);
    let (abort_tx, abort_rx) = oneshot::channel();
    let abort = BodyAbort(Rc::new(Cell::new(Some(abort_tx))));
    (
        BodySink {
            tx: Some(tx),
            abort: Some(abort.clone()),
            remaining: Cell::new(length),
        },
        abort,
        ChannelBody {
            rx: Some(rx),
            abort: Some(abort_rx),
            length,
        },
    )
}

/// The failure of an aborted body.
#[derive(Debug)]
pub struct Aborted;

impl fmt::Display for Aborted {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("the body was aborted")
    }
}

impl Error for Aborted {}

impl Body for ChannelBody {
    type Data = Bytes;
    type Error = Aborted;

    fn poll_frame(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
    ) -> Poll<Option<Result<Frame<Bytes>, Aborted>>> {
        let this = self.get_mut();
        if let Some(abort) = this.abort.as_mut() {
            match abort.poll_unpin(cx) {
                Poll::Ready(Ok(())) => return Poll::Ready(Some(Err(Aborted))),
                // The abort handle was dropped unused: nothing more to watch.
                Poll::Ready(Err(_)) => this.abort = None,
                Poll::Pending => {}
            }
        }
        let Some(rx) = &mut this.rx else {
            return Poll::Ready(None);
        };
        rx.poll_recv(cx)
            .map(|chunk| chunk.map(|data| Ok(Frame::data(data))))
    }

    // Only a body that was built empty: hyper drops the `Content-Length: 0` of a message whose
    // body says it has ended and, for a response, writes its own after the other headers.
    fn is_end_stream(&self) -> bool {
        self.rx.is_none()
    }

    fn size_hint(&self) -> SizeHint {
        self.length.map_or_else(SizeHint::new, SizeHint::with_exact)
    }
}

// =======================================================================================
// Headers

/// hyper parses at most this many headers per message (its default is 100). kj bounds only the
/// header block's size (128 KiB), so the count limit is set well above what real messages carry.
pub const MAX_HEADERS: usize = 16 * 1024;

/// kj's builtin headers through `Host`, in the order kj writes them
/// (`KJ_HTTP_FOR_EACH_BUILTIN_HEADER`), ahead of every other header.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Builtin {
    Connection,
    KeepAlive,
    Te,
    Trailer,
    Upgrade,
    ContentLength,
    TransferEncoding,
    SecWebSocketKey,
    SecWebSocketVersion,
    SecWebSocketAccept,
    SecWebSocketExtensions,
    Host,
}

/// The [`Builtin`] headers as kj's table spells them, indexed by the enum.
const BUILTIN: [&str; 12] = [
    "Connection",
    "Keep-Alive",
    "TE",
    "Trailer",
    "Upgrade",
    "Content-Length",
    "Transfer-Encoding",
    "Sec-WebSocket-Key",
    "Sec-WebSocket-Version",
    "Sec-WebSocket-Accept",
    "Sec-WebSocket-Extensions",
    "Host",
];

/// The [`Builtin`] headers' names, indexed by the enum.
const BUILTIN_NAMES: [http::HeaderName; BUILTIN.len()] = [
    header::CONNECTION,
    http::HeaderName::from_static("keep-alive"),
    header::TE,
    header::TRAILER,
    header::UPGRADE,
    header::CONTENT_LENGTH,
    header::TRANSFER_ENCODING,
    header::SEC_WEBSOCKET_KEY,
    header::SEC_WEBSOCKET_VERSION,
    header::SEC_WEBSOCKET_ACCEPT,
    header::SEC_WEBSOCKET_EXTENSIONS,
    header::HOST,
];

/// The builtin headers a message's protocol sets itself (kj's `connectionHeaders`): the
/// application's values for them are not sent.
#[derive(Clone, Copy, Debug)]
pub enum Protocol {
    /// A response to HEAD whose application described the body: `Connection` through `Upgrade`.
    HeadResponse,
    /// A request or a response: `Connection` through `Transfer-Encoding`.
    Message,
    /// A WebSocket handshake: `Connection` through `Sec-WebSocket-Extensions`.
    WebSocket,
}

impl Protocol {
    /// How many of the builtin headers, from the first, are the protocol's.
    const fn count(self) -> usize {
        match self {
            Self::HeadResponse => Builtin::ContentLength as usize,
            Self::Message => Builtin::SecWebSocketKey as usize,
            Self::WebSocket => Builtin::Host as usize,
        }
    }
}

/// Outgoing headers, written as kj writes them.
///
/// kj writes the headers of its table first, in the table's order and spelling, then the rest in
/// the order they were added, which is the order `kj::HttpHeaders::forEach` yields. The table
/// starts with the [`Builtin`] headers, some of which the protocol sets in place of the
/// application ([`Protocol`]); a `Head` keeps those apart so that they go out first whoever set
/// them, and hyper, finding its framing and `Connection` headers already there, adds none at
/// the end.
///
/// `http::HeaderName` lowercases, so the spellings ride along in hyper's `HeaderCaseMap`
/// extension, which its encoder honors (made public by
/// patches/rust/crates/hyper/public-header-case-map.patch). hyper title-cases a name it has no
/// spelling for (kj-hyper sets `title_case_headers`), so a message whose names are all spelled as
/// hyper title-cases them carries no extension. hyper pairs a
/// name's spellings with its values in order and title-cases the values past its last spelling,
/// so a name with a spelling for any of its values gets one for each.
///
/// kj may free its headers once the call that passed them returns, while hyper writes them
/// later, so they are copied: each value and spelling into one buffer that they share as
/// `Bytes` slices, rather than into an allocation of its own.
pub struct Head {
    builtin: [Option<http::HeaderValue>; BUILTIN.len()],
    /// Every other header, in kj's order, with its spelling if hyper would write it otherwise.
    others: Vec<(http::HeaderName, http::HeaderValue, Option<Bytes>)>,
    /// Whether any of `others` has a spelling.
    spelled: bool,
    /// Holds the values and spellings appended so far, each split off as it is copied in.
    buffer: BytesMut,
}

impl Head {
    /// Everything the application set.
    pub fn new(headers: &HttpHeaders) -> Self {
        let mut head = Self::empty();
        for_each_header(headers, &mut head);
        head
    }

    #[must_use]
    pub fn empty() -> Self {
        Self {
            builtin: Default::default(),
            others: Vec::new(),
            spelled: false,
            buffer: BytesMut::new(),
        }
    }

    /// Makes room for `headers` more headers whose names and values total `bytes`, before
    /// they are appended.
    pub fn reserve(&mut self, headers: usize, bytes: usize) {
        self.others.reserve(headers);
        self.buffer.reserve(bytes);
    }

    /// One header, in kj's order; one whose value `http` refuses is dropped. kj refuses the same
    /// values (NUL, CR and LF), so none of kj's own headers is.
    pub fn append(&mut self, name: &[u8], value: &[u8]) {
        if let Ok(value) = http::HeaderValue::from_maybe_shared(self.share(value)) {
            self.append_value(name, value);
        }
    }

    /// One header, its value already in the buffer ([`Self::share`]).
    fn append_value(&mut self, name: &[u8], value: http::HeaderValue) {
        let builtin = BUILTIN
            .iter()
            .position(|spelling| spelling.as_bytes().eq_ignore_ascii_case(name));
        if let Some(builtin) = builtin {
            self.builtin[builtin] = Some(value);
        } else if let Ok(header) = http::HeaderName::from_bytes(name) {
            let spelling = (!is_title_case(name)).then(|| self.share(name));
            self.spelled |= spelling.is_some();
            self.others.push((header, value, spelling));
        }
    }

    /// `data` copied into the buffer, as bytes that share it.
    fn share(&mut self, data: &[u8]) -> Bytes {
        self.buffer.extend_from_slice(data);
        self.buffer.split().freeze()
    }

    /// Drops the application's values of the headers that are `protocol`'s to set.
    pub fn claim(&mut self, protocol: Protocol) {
        self.builtin[..protocol.count()].fill(None);
    }

    pub fn set(&mut self, builtin: Builtin, value: http::HeaderValue) {
        self.builtin[builtin as usize] = Some(value);
    }

    #[must_use]
    pub const fn has(&self, builtin: Builtin) -> bool {
        self.builtin[builtin as usize].is_some()
    }

    /// Frames a body of `length` bytes, or a chunked one when the length is unknown.
    pub fn frame(&mut self, length: Option<u64>) {
        match length {
            Some(length) => self.set(Builtin::ContentLength, http::HeaderValue::from(length)),
            None => self.set(
                Builtin::TransferEncoding,
                http::HeaderValue::from_static("chunked"),
            ),
        }
    }

    /// Installs the headers and their spellings on a message's parts.
    pub fn apply(self, headers: &mut http::HeaderMap, extensions: &mut http::Extensions) {
        let builtins = self.builtin.iter().flatten().count();
        let mut map = http::HeaderMap::with_capacity(self.others.len() + builtins);
        let mut spellings = None;
        for ((spelling, name), value) in BUILTIN.into_iter().zip(BUILTIN_NAMES).zip(self.builtin) {
            let Some(value) = value else {
                continue;
            };
            // A builtin header has this one value, and `others` has none of its name.
            if !is_title_case(spelling.as_bytes()) {
                spellings
                    .get_or_insert_with(HeaderCaseMap::default)
                    .append(&name, Bytes::from_static(spelling.as_bytes()));
            }
            map.append(name, value);
        }
        for (name, value, spelling) in self.others {
            if self.spelled {
                match spelling {
                    Some(spelling) => {
                        let spellings = spellings.get_or_insert_with(HeaderCaseMap::default);
                        // Only backfill earlier title-cased occurrences when this name already
                        // appeared in `map` without a spelling entry.
                        if map.contains_key(&name)
                            && spellings.get_all_internal(&name).next().is_none()
                        {
                            let title = title_case(&name);
                            for _ in map.get_all(&name) {
                                spellings.append(&name, title.clone());
                            }
                        }
                        spellings.append(&name, spelling);
                    }
                    None if map.contains_key(&name) => {
                        if let Some(spellings) = spellings.as_mut()
                            && spellings.get_all_internal(&name).next().is_some()
                        {
                            spellings.append(&name, title_case(&name));
                        }
                    }
                    None => {}
                }
            }
            map.append(name, value);
        }
        *headers = map;
        // Replace any spellings already there, as `headers` was, so they can't apply to the wrong
        // headers.
        if let Some(spellings) = spellings {
            extensions.insert(spellings);
        } else {
            extensions.remove::<HeaderCaseMap>();
        }
    }
}

/// One byte of hyper's title-casing rule: uppercase at the start or after `-`, lowercase
/// everywhere else. Both [`is_title_case`] and [`title_case`] derive from this so they cannot
/// drift.
fn title_cased_byte(byte: u8, after_dash: &mut bool) -> u8 {
    let out = if *after_dash {
        byte.to_ascii_uppercase()
    } else {
        byte.to_ascii_lowercase()
    };
    *after_dash = byte == b'-';
    out
}

/// Whether hyper's title-casing of the lowercased `spelling` gives `spelling` back.
fn is_title_case(spelling: &[u8]) -> bool {
    let mut after_dash = true;
    spelling
        .iter()
        .all(|&b| title_cased_byte(b, &mut after_dash) == b)
}

/// `name` as hyper title-cases it.
fn title_case(name: &http::HeaderName) -> Bytes {
    let mut after_dash = true;
    let cased: Vec<u8> = name
        .as_str()
        .bytes()
        .map(|b| title_cased_byte(b, &mut after_dash))
        .collect();
    cased.into()
}

/// Incoming headers borrowed from hyper so [`Self::to_kj`] can write them directly into a
/// C++-allocated arena that `kj::HttpHeaders` owns and points into.
pub struct HeaderBlock<'a> {
    map: &'a http::HeaderMap,
    spellings: Option<&'a HeaderCaseMap>,
}

impl<'a> HeaderBlock<'a> {
    #[must_use]
    pub fn new(map: &'a http::HeaderMap, extensions: &'a http::Extensions) -> Self {
        Self {
            map,
            spellings: extensions.get::<HeaderCaseMap>(),
        }
    }

    /// The headers as `kj::HttpHeaders` over `table`, which they borrow.
    ///
    /// # Errors
    ///
    /// A header whose name or value kj rejects.
    pub fn to_kj<'t>(&self, table: &'t HttpHeaderTable) -> Result<Borrowing<'t, HttpHeaders>> {
        const STACK_PAIRS: usize = 64;

        if self.map.is_empty() {
            return Ok(empty_headers(table));
        }

        // Size the exact arena and collect lengths into a stack buffer for typical header counts,
        // falling back to a heap Vec only for messages with more than 64 headers.
        let mut stack_lens = [0u32; STACK_PAIRS * 2];
        let mut heap_lens = Vec::new();
        let lens_buf: &mut [u32] = if self.map.len() > STACK_PAIRS {
            heap_lens.resize(self.map.len() * 2, 0);
            &mut heap_lens
        } else {
            &mut stack_lens
        };
        let mut count = 0usize;
        let mut arena_size = 0usize;

        for (name, value) in self.map {
            let (Ok(name_len), Ok(value_len)) = (
                u32::try_from(name.as_str().len()),
                u32::try_from(value.len()),
            ) else {
                continue;
            };
            arena_size += name.as_str().len() + value.len() + 2;
            lens_buf[count * 2] = name_len;
            lens_buf[count * 2 + 1] = value_len;
            count += 1;
        }
        if count == 0 {
            return Ok(empty_headers(table));
        }
        let lens = &lens_buf[..count * 2];

        headers_from_arena(table, arena_size, lens, |buf| {
            let mut offset = 0usize;
            let mut last: Option<&http::HeaderName> = None;
            let mut spelled = None;
            for (name, value) in self.map {
                if u32::try_from(name.as_str().len()).is_err()
                    || u32::try_from(value.len()).is_err()
                {
                    continue;
                }
                if last != Some(name) {
                    last = Some(name);
                    spelled = self.spellings.map(|s| s.get_all_internal(name));
                }
                let spelling = spelled.as_mut().and_then(Iterator::next);
                let name_bytes = spelling
                    .filter(|s| s.len() == name.as_str().len())
                    .map_or(name.as_str().as_bytes(), |s| s.as_ref());
                let val_bytes = value.as_bytes();

                buf[offset..offset + name_bytes.len()].copy_from_slice(name_bytes);
                offset += name_bytes.len();
                buf[offset] = 0;
                offset += 1;
                buf[offset..offset + val_bytes.len()].copy_from_slice(val_bytes);
                offset += val_bytes.len();
                buf[offset] = 0;
                offset += 1;
            }
            debug_assert_eq!(offset, buf.len());
        })
    }
}

#[cfg(test)]
#[path = "body-test.rs"]
mod tests;
