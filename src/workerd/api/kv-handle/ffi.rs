// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! The bridge to `ffi.h`, through which [`KvHandle`](crate::KvHandle) sends KV's requests through
//! C++ `KvIo` and tags its span, and through which C++ creates a `KvHandle`.

use std::cell::OnceCell;
use std::ffi::CStr;
use std::sync::Arc;

pub use bridge::KvOpType;
use channel_interop::Fetcher;
use io_context::IoContextRef;
use jsg::ToJS;
use jsg::v8;
use kj_rs::KjMaybe;
use kj_rs::KjOwn;
use kj_rs::KjRc;
use kj_rs::LoopChecked;

use crate::KvHandle;

// Every function that takes an isolate takes the isolate of the caller's lock, locked by this
// thread with a context entered and a `HandleScope` open, and handles in that scope.
#[cxx::bridge(namespace = "workerd::api::kv_handle")]
#[expect(
    unsafe_code,
    reason = "the cxx bridge expands to unsafe FFI glue, and the shims take C++'s raw isolate"
)]
#[expect(
    clippy::too_many_arguments,
    reason = "the shims take each part of a request as its own argument, as KvIo does"
)]
pub mod bridge {
    #[namespace = "workerd::rust::jsg"]
    unsafe extern "C++" {
        include!("workerd/rust/jsg/ffi.h");
        include!("workerd/rust/jsg/v8.rs.h");
        type Isolate = jsg::v8::ffi::Isolate;
        type Local = jsg::v8::ffi::Local;
        type MaybeLocal = jsg::v8::ffi::MaybeLocal;
    }

    #[namespace = "workerd::rust::jsg_cpp"]
    unsafe extern "C++" {
        include!("workerd/rust/jsg-cpp/jsg-cpp.h");
        type CppRef = jsg_cpp::CppRef;
    }

    #[namespace = "workerd::api"]
    unsafe extern "C++" {
        include!("workerd/api/kv-handle/ffi.h");

        /// C++ `api::KvIo` (`kv-io.h`), the I/O half of a KV binding.
        type KvIo;

        /// C++ `api::KvSpan` (`kv-io.h`), a KV operation's span, refcounted so that `KvIo`
        /// tags it too.
        type KvSpan;
    }

    /// One of the headers every request of a binding carries besides the ones KV's protocol
    /// needs, as a startup snapshot keeps it.
    struct KvHeader {
        name: Vec<u8>,
        value: Vec<u8>,
    }

    /// The operation a get counts as, C++ `LimitEnforcer::KvOpType` by its alias in `ffi.h`.
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    #[repr(i32)]
    enum KvOpType {
        GET,
        GET_WITH,
    }

    unsafe extern "C++" {
        type KvOpType;

        // A key or name of a span is the bytes of a string literal with its NUL, which the span
        // keeps without copying, so it must be `'static`.
        unsafe fn kv_span_start(io_context_id: u64, name: &[u8]) -> Result<KjRc<KvSpan>>;
        unsafe fn kv_span_set_tag_bool(span: &KvSpan, key: &[u8], value: bool);
        unsafe fn kv_span_set_tag_int(span: &KvSpan, key: &[u8], value: i64);
        unsafe fn kv_span_set_tag_bytes(span: &KvSpan, key: &[u8], value: &[u8]);

        // Each returns false with an exception pending if the C++ threw, and otherwise sets
        // `result` to a promise.
        unsafe fn kv_io_get(
            isolate: *mut Isolate,
            io: &KvIo,
            io_context_id: u64,
            span: KjRc<KvSpan>,
            key: &[u8],
            cache_ttl: KjMaybe<i32>,
            op: KvOpType,
            value_type: KjMaybe<&[u8]>,
            result: &mut MaybeLocal,
        ) -> bool;
        unsafe fn kv_io_get_bulk(
            isolate: *mut Isolate,
            io: &KvIo,
            io_context_id: u64,
            span: KjRc<KvSpan>,
            body: &str,
            result: &mut MaybeLocal,
        ) -> bool;
        unsafe fn kv_io_list(
            isolate: *mut Isolate,
            io: &KvIo,
            io_context_id: u64,
            span: KjRc<KvSpan>,
            limit: KjMaybe<i32>,
            prefix: KjMaybe<&[u8]>,
            cursor: KjMaybe<&[u8]>,
            result: &mut MaybeLocal,
        ) -> bool;
        unsafe fn kv_io_put(
            isolate: *mut Isolate,
            io: &KvIo,
            io_context_id: u64,
            span: KjRc<KvSpan>,
            key: &[u8],
            expiration: KjMaybe<i32>,
            expiration_ttl: KjMaybe<i32>,
            metadata: KjMaybe<&str>,
            body: Local,
            result: &mut MaybeLocal,
        ) -> bool;
        unsafe fn kv_io_new_fetcher(
            isolate: *mut Isolate,
            io: &KvIo,
            result: &mut KjMaybe<KjOwn<CppRef>>,
        ) -> bool;
        unsafe fn kv_io_delete(
            isolate: *mut Isolate,
            io: &KvIo,
            io_context_id: u64,
            span: KjRc<KvSpan>,
            key: &[u8],
            result: &mut MaybeLocal,
        ) -> bool;

        fn kv_io_channel(io: &KvIo, channel: &mut u32) -> bool;
        fn kv_io_headers(io: &KvIo) -> Vec<KvHeader>;
        fn kv_io_restore(channel: u32, headers: &[KvHeader]) -> KjOwn<KvIo>;
    }

    extern "Rust" {
        /// A new `KvHandle` named `binding_name` that sends its requests through `io`
        /// (`api::newKvHandle()`, `kv-handle.h`).
        unsafe fn kv_handle_new(
            isolate: *mut Isolate,
            io: KjOwn<KvIo>,
            binding_name: &[u8],
        ) -> MaybeLocal;
    }

    impl KjOwn<KvIo> {}
}

/// # Safety
/// C++ calls this with the isolate locked, a context entered and a `HandleScope` open.
#[expect(unsafe_code, reason = "C++ passes its raw isolate")]
unsafe fn kv_handle_new(
    isolate: *mut bridge::Isolate,
    io: KjOwn<bridge::KvIo>,
    binding_name: &[u8],
) -> bridge::MaybeLocal {
    // SAFETY: forwarded from the caller.
    unsafe {
        v8::run_ffi_callback(isolate, |lock| {
            let handle = KvHandle::new(Io::new(lock, io), binding_name.to_vec());
            jsg::Rc::new(lock, handle).to_js(lock)
        })
    }
}

/// A binding's C++ `KvIo`, which only its isolate's lock guards, as it guards the C++
/// `KvNamespace` that holds one.
pub enum Io {
    /// One C++ made, with what a startup snapshot keeps of it.
    Made { io: GuardedIo, snapshot: IoSnapshot },
    /// One restored from a startup snapshot, which restores it without a lock: the `KvIo` is made
    /// on first use, under the lock.
    Restored {
        snapshot: IoSnapshot,
        io: OnceCell<GuardedIo>,
    },
}

type GuardedIo = jsg::LockGuarded<KjOwn<bridge::KvIo>>;

// `KvIo` holds no JavaScript handles.
jsg::jsg_traced_unchecked!(Io);

/// What a startup snapshot keeps of a `KvIo`, as C++ `KvIo::tryCloneForSnapshot()` keeps it: the
/// channel's number, `None` if it is not a numbered one, which a snapshot can't keep; and, for a
/// numbered one, a copy of the additional headers, shared by the copies of the snapshot.
///
/// The copy is Rust's own, since a snapshot must be `Send` and `Sync` and a C++ object is neither
/// to Rust.
#[derive(Clone, Default)]
pub struct IoSnapshot {
    channel: Option<u32>,
    headers: Arc<[bridge::KvHeader]>,
}

// The headers hold no JavaScript handles.
jsg::jsg_traced_unchecked!(IoSnapshot);

impl Io {
    fn new(lock: &mut jsg::Lock<'_>, io: KjOwn<bridge::KvIo>) -> Self {
        let mut channel = 0;
        let snapshot = if bridge::kv_io_channel(&io, &mut channel) {
            IoSnapshot {
                channel: Some(channel),
                headers: bridge::kv_io_headers(&io).into(),
            }
        } else {
            IoSnapshot::default()
        };
        Self::Made {
            io: guard(lock, io),
            snapshot,
        }
    }

    /// An `Io` restored from `snapshot`.
    pub fn restore(snapshot: &IoSnapshot) -> Self {
        Self::Restored {
            snapshot: snapshot.clone(),
            io: OnceCell::new(),
        }
    }

    /// Whether a startup snapshot can keep this `Io`: whether its channel is a numbered one.
    pub const fn can_snapshot(&self) -> bool {
        self.snapshot_ref().channel.is_some()
    }

    /// What a startup snapshot keeps of this `Io`.
    pub fn snapshot(&self) -> IoSnapshot {
        self.snapshot_ref().clone()
    }

    const fn snapshot_ref(&self) -> &IoSnapshot {
        match self {
            Self::Made { snapshot, .. } | Self::Restored { snapshot, .. } => snapshot,
        }
    }

    /// The `KvIo`, which a restored `Io` makes now if it has not yet.
    fn kv_io<'a, 's: 'a>(&'a self, lock: &mut jsg::Lock<'s>) -> jsg::Result<&'a bridge::KvIo> {
        let guarded = match self {
            Self::Made { io, .. } => io,
            Self::Restored { snapshot, io } => {
                if io.get().is_none() {
                    let channel = snapshot.channel.ok_or_else(|| {
                        jsg::Error::new_internal_error("a snapshot keeps a numbered channel")
                    })?;
                    let made = bridge::kv_io_restore(channel, &snapshot.headers);
                    let _ = io.set(guard(lock, made));
                }
                io.get()
                    .ok_or_else(|| jsg::Error::new_internal_error("a restored KvIo is made"))?
            }
        };
        Ok(guarded.get(lock))
    }

    /// `io.get()`: a promise for `{ value, metadata, cacheStatus }`, an object with a null
    /// prototype, so that no `then` a script defines is read when it resolves: the value a string,
    /// `ArrayBuffer` or `ReadableStream`, or, for the type "json", what it parses to, or null for
    /// a missing key; what the metadata parses to, or null; and the cache status, a string or
    /// null. The span ends once the response's headers have arrived, unless something else holds
    /// it.
    #[expect(
        clippy::too_many_arguments,
        reason = "the arguments of C++ `KvIo::get()`"
    )]
    #[expect(unsafe_code, reason = "calls a shim")]
    pub fn get<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        context: &IoContextRef<'s>,
        span: Span,
        key: &[u8],
        cache_ttl: Option<i32>,
        op: KvOpType,
        value_type: Option<&[u8]>,
    ) -> jsg::Result<v8::Local<'s, v8::Promise>> {
        let io = self.kv_io(lock)?;
        let span = span.into_kj();
        // SAFETY: `promise_from_shim` calls the shim with the lock's isolate.
        promise_from_shim(lock, |isolate, result| unsafe {
            bridge::kv_io_get(
                isolate,
                io,
                context.as_ffi(),
                span,
                key,
                KjMaybe::from(cache_ttl),
                op,
                KjMaybe::from(value_type),
                result,
            )
        })
    }

    /// `io.getBulk()`: a promise for `{ result }`, an object with a null prototype, as for
    /// [`Self::get`]: what the response's JSON parses to.
    #[expect(unsafe_code, reason = "calls a shim")]
    pub fn get_bulk<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        context: &IoContextRef<'s>,
        span: &Span,
        body: &str,
    ) -> jsg::Result<v8::Local<'s, v8::Promise>> {
        let io = self.kv_io(lock)?;
        let span = span.to_kj();
        // SAFETY: `promise_from_shim` calls the shim with the lock's isolate.
        promise_from_shim(lock, |isolate, result| unsafe {
            bridge::kv_io_get_bulk(isolate, io, context.as_ffi(), span, body, result)
        })
    }

    /// `io.list()`: a promise for `{ listing, cacheStatus }`, an object with a null prototype, as
    /// for [`Self::get`]: what the response's JSON parses to, and the cache status, a string or
    /// null.
    #[expect(unsafe_code, reason = "calls a shim")]
    pub fn list<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        context: &IoContextRef<'s>,
        span: &Span,
        limit: Option<i32>,
        prefix: Option<&[u8]>,
        cursor: Option<&[u8]>,
    ) -> jsg::Result<v8::Local<'s, v8::Promise>> {
        let io = self.kv_io(lock)?;
        let span = span.to_kj();
        // SAFETY: `promise_from_shim` calls the shim with the lock's isolate.
        promise_from_shim(lock, |isolate, result| unsafe {
            bridge::kv_io_list(
                isolate,
                io,
                context.as_ffi(),
                span,
                KjMaybe::from(limit),
                KjMaybe::from(prefix),
                KjMaybe::from(cursor),
                result,
            )
        })
    }

    /// `io.put()` of `body`, a string or an object, which C++ unwraps as `KvNamespace::put()`
    /// does: a promise for its completion, which holds the span until it settles.
    #[expect(
        clippy::too_many_arguments,
        reason = "the arguments of C++ `KvIo::put()`"
    )]
    #[expect(unsafe_code, reason = "calls a shim")]
    pub fn put<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        context: &IoContextRef<'s>,
        span: Span,
        key: &[u8],
        expiration: Option<i32>,
        expiration_ttl: Option<i32>,
        metadata: Option<&str>,
        body: v8::Local<'s, v8::Value>,
    ) -> jsg::Result<v8::Local<'s, v8::Promise>> {
        let io = self.kv_io(lock)?;
        let span = span.into_kj();
        // SAFETY: `promise_from_shim` calls the shim with the lock's isolate, and `body` is a
        // handle in the lock's scope.
        promise_from_shim(lock, |isolate, result| unsafe {
            bridge::kv_io_put(
                isolate,
                io,
                context.as_ffi(),
                span,
                key,
                KjMaybe::from(expiration),
                KjMaybe::from(expiration_ttl),
                KjMaybe::from(metadata),
                body.into_ffi(),
                result,
            )
        })
    }

    /// `io.delete_()`: a promise for its completion, which holds the span until it settles.
    #[expect(unsafe_code, reason = "calls a shim")]
    pub fn delete<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        context: &IoContextRef<'s>,
        span: Span,
        key: &[u8],
    ) -> jsg::Result<v8::Local<'s, v8::Promise>> {
        let io = self.kv_io(lock)?;
        let span = span.into_kj();
        // SAFETY: `promise_from_shim` calls the shim with the lock's isolate.
        promise_from_shim(lock, |isolate, result| unsafe {
            bridge::kv_io_delete(isolate, io, context.as_ffi(), span, key, result)
        })
    }

    /// `io.newFetcher()`: a new `Fetcher` on the binding's channel, as C++ makes one for each
    /// call of the channel's RPC methods.
    #[expect(unsafe_code, reason = "calls a shim")]
    pub fn new_fetcher(&self, lock: &mut jsg::Lock<'_>) -> jsg::Result<jsg_cpp::Ref<Fetcher>> {
        let io = self.kv_io(lock)?;
        // SAFETY: the shim instantiates callCppForRef with api::Fetcher, and `call_cpp_for_ref`
        // calls it with the lock's isolate.
        let fetcher = unsafe {
            jsg_cpp::call_cpp_for_ref(lock, |isolate, result| {
                bridge::kv_io_new_fetcher(isolate, io, result)
            })
        }?;
        jsg_cpp::set_by_shim(fetcher)
    }
}

/// `io`, guarded by the lock of `lock`'s isolate.
#[expect(unsafe_code, reason = "a `KvIo` is guarded by its isolate's lock")]
fn guard(lock: &mut jsg::Lock<'_>, io: KjOwn<bridge::KvIo>) -> GuardedIo {
    // SAFETY: `io` was made for `lock`'s isolate, by C++ or from a snapshot under that isolate's
    // lock. It is bound to no thread: its strings and channel, a number or an `IoOwn`, may be used
    // under the isolate's lock on any thread, and dropped without it, as the `KvIo` of a C++
    // `KvNamespace` is.
    unsafe { jsg::LockGuarded::new(lock, io) }
}

/// Calls a shim that sets its result to a promise, and returns the promise.
#[expect(unsafe_code, reason = "takes the handle the shim sets")]
fn promise_from_shim<'s>(
    lock: &mut jsg::Lock<'s>,
    shim: impl FnOnce(*mut bridge::Isolate, &mut bridge::MaybeLocal) -> bool,
) -> jsg::Result<v8::Local<'s, v8::Promise>> {
    let mut slot = bridge::MaybeLocal::default();
    jsg_cpp::call_cpp(lock, |isolate| shim(isolate, &mut slot))?;
    // SAFETY: a shim that sets `slot` sets it to a handle in the lock's scope `'s`.
    let value: Option<v8::Local<'s, v8::Value>> = unsafe { v8::Local::from_ffi_maybe(slot) };
    let value = jsg_cpp::set_by_shim(value)?;
    v8::Local::<v8::Promise>::try_from(value)
        .map_err(|_| jsg::Error::new_internal_error("a KV shim's result is a promise"))
}

/// A KV operation's span: a reference to C++ `KvSpan`, which `KvIo` also holds while it reads a
/// response, to tag it with what the response says. The span ends when the last reference is
/// dropped.
///
/// It belongs to the event loop of the request that started it, as the C++ references do, and
/// using or dropping it off that loop panics or aborts. A promise reaction's data, which the
/// garbage collector may drop on any thread, holds it in an `IoOwned`, which leaves it to the
/// `IoContext` to drop.
pub struct Span(LoopChecked<KjRc<bridge::KvSpan>>);

// A span holds no JavaScript handles.
jsg::jsg_traced_unchecked!(Span);

/// A tag's value.
pub enum Tag<'v> {
    Bool(bool),
    Int(i64),
    Bytes(&'v [u8]),
}

impl From<bool> for Tag<'_> {
    fn from(value: bool) -> Self {
        Self::Bool(value)
    }
}

impl From<i32> for Tag<'_> {
    fn from(value: i32) -> Self {
        Self::Int(i64::from(value))
    }
}

impl From<i64> for Tag<'_> {
    fn from(value: i64) -> Self {
        Self::Int(value)
    }
}

impl<'v> From<&'v [u8]> for Tag<'v> {
    fn from(value: &'v [u8]) -> Self {
        Self::Bytes(value)
    }
}

impl<'v> From<&'v str> for Tag<'v> {
    fn from(value: &'v str) -> Self {
        Self::Bytes(value.as_bytes())
    }
}

impl<'v> From<&'v CStr> for Tag<'v> {
    fn from(value: &'v CStr) -> Self {
        Self::Bytes(value.to_bytes())
    }
}

impl Span {
    /// Starts a span of `context`'s request named `name`, as C++ `makeUserTraceSpan()` does.
    ///
    /// # Errors
    /// Fails unless `context` is the current `IoContext`.
    #[expect(unsafe_code, reason = "calls a shim and makes a `LoopChecked`")]
    pub fn start(context: &IoContextRef<'_>, name: &'static CStr) -> jsg::Result<Self> {
        // SAFETY: `name` is `'static`.
        let span = unsafe { bridge::kv_span_start(context.as_ffi(), name.to_bytes_with_nul()) }?;
        // SAFETY: the current `IoContext` made the span, on this event loop, and every other
        // reference to it is held by `KvIo`'s continuations, or by attachments the `IoContext`
        // owns, all of which are used and dropped on this loop.
        Ok(Self(unsafe { LoopChecked::new(span) }))
    }

    /// Sets tag `key` to `value`, as C++ `TraceContext::setTag()` does.
    ///
    /// # Panics
    /// Panics off the span's event loop.
    #[expect(unsafe_code, reason = "calls a shim")]
    pub fn set_tag<'v>(&self, key: &'static CStr, value: impl Into<Tag<'v>>) {
        let key = key.to_bytes_with_nul();
        let value = value.into();
        self.with(|span| match value {
            // SAFETY: `key` is `'static`.
            Tag::Bool(value) => unsafe { bridge::kv_span_set_tag_bool(span, key, value) },
            // SAFETY: as above.
            Tag::Int(value) => unsafe { bridge::kv_span_set_tag_int(span, key, value) },
            // SAFETY: as above.
            Tag::Bytes(value) => unsafe { bridge::kv_span_set_tag_bytes(span, key, value) },
        });
    }

    /// Another reference to the span, for C++ to hold.
    fn to_kj(&self) -> KjRc<bridge::KvSpan> {
        self.with(Clone::clone)
    }

    /// This reference to the span, for C++ to hold.
    #[expect(
        clippy::panic,
        reason = "using a span off its event loop is a bug in the caller"
    )]
    fn into_kj(self) -> KjRc<bridge::KvSpan> {
        let Ok(span) = self.0.into_inner() else {
            panic!("KV span used off its event loop");
        };
        span
    }

    #[expect(
        clippy::panic,
        reason = "using a span off its event loop is a bug in the caller"
    )]
    fn with<R>(&self, f: impl FnOnce(&KjRc<bridge::KvSpan>) -> R) -> R {
        match self.0.with(f) {
            Ok(r) => r,
            Err(err) => panic!("{}", err.what()),
        }
    }
}
