// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

//! `KvHandle`, a KV namespace binding implemented in Rust over C++ `KvIo`.
//!
//! Its methods take the parameter types of C++ `KvNamespace`'s methods (`kv.h`), so that Rust JSG
//! converts them as C++ JSG does, and do the half of each operation that `kv.c++` does: validate
//! the key, tag the span with the request and turn the response into the value the method
//! resolves to, with C++'s error messages. `KvIo` (`ffi.rs`) builds and sends the request, reads
//! the response and tags the span with what it says, and its shims parse the response's JSON. The
//! one difference in what a method returns: a bulk `get()` resolves to an array of `[key, value]`
//! entries, or to what an optional `makeMap` function makes of them.
//!
//! C++ creates a handle (`api::newKvHandle()`, `kv-handle.h`); JavaScript can't.

mod ffi;
mod options;

use std::ffi::CStr;

use ffi::Io;
use ffi::IoSnapshot;
use ffi::KvOpType;
use ffi::Span;
use io_context::IoContextRef;
use io_context::IoOwned;
use jsg::JsString;
use jsg::NullOrUndefined;
use jsg::ToJS;
use jsg::v8;
use jsg_macros::jsg_method;
use jsg_macros::jsg_oneof;
use jsg_macros::jsg_resource;
use options::GetOptions;
use options::GetWithMetadataResult;
use options::ListOptions;
use options::PutOptions;

/// The longest key KV takes, in UTF-8 bytes, as documented in Cloudflare's Workers KV limits.
const MAX_KEY_LENGTH: usize = 512;

/// The longest value of a bulk `get()`'s `keys` tag, in bytes.
const MAX_KEYS_TAG_LENGTH: usize = 512;

// Named as the C++ class, which the errors of argument conversion name.
#[jsg_resource(name = "KvNamespace")]
pub struct KvHandle {
    io: Io,
    /// The binding's name, as C++ holds it: bytes.
    binding_name: Vec<u8>,
}

/// A key, or another string argument that C++ takes as a `kj::String`: a `JsString`, so that a
/// lone surrogate is sent as C++ sends it, which conversion errors name `string`, as C++ JSG
/// names a `kj::String`.
#[derive(Clone, Copy)]
pub struct Key<'s>(v8::Local<'s, v8::String>);

impl<'s> std::ops::Deref for Key<'s> {
    type Target = v8::Local<'s, v8::String>;

    fn deref(&self) -> &Self::Target {
        &self.0
    }
}

impl jsg::Type for Key<'_> {
    const UNION_TYPES: jsg::UnionTypes = jsg::UnionTypes::STRING;

    fn class_name() -> &'static str {
        "string"
    }
}

impl jsg::rtti::TypeInfo for Key<'_> {
    fn describe(_cx: &mut jsg::rtti::Context) -> jsg::rtti::Type {
        jsg::rtti::Type::String
    }
}

impl<'s> jsg::FromJS<'s> for Key<'s> {
    type ResultType = Self;

    const UNION_MEMBER: jsg::UnionMember = jsg::UnionMember::String;

    fn type_name() -> String {
        <Self as jsg::Type>::class_name().to_owned()
    }

    fn from_js(lock: &mut jsg::Lock<'s>, value: v8::Local<'s, v8::Value>) -> jsg::Result<Self> {
        Ok(Self(*JsString::from_js(lock, value)?))
    }
}

/// The first argument of `get()`: a key or keys, in the order C++ `get()`'s errors name them.
#[jsg_oneof]
pub enum Name<'s> {
    Key(Key<'s>),
    Keys(Vec<Key<'s>>),
}

/// The first argument of `getWithMetadata()`, as for `get()`, in the order C++
/// `getWithMetadata()`'s errors name them.
#[jsg_oneof]
pub enum NameWithMetadata<'s> {
    Keys(Vec<Key<'s>>),
    Key(Key<'s>),
}

/// The second argument of `get()` and `getWithMetadata()`: a type, or options.
#[jsg_oneof]
pub enum GetOptionsArg<'s> {
    Type(Key<'s>),
    Options(GetOptions),
}

/// C++ `KvNamespace::PutBody`: a string, or an object that must be a body.
#[jsg_oneof]
pub enum PutBody<'s> {
    String(Key<'s>),
    Object(v8::Local<'s, v8::Object>),
}

/// What a startup snapshot keeps of a `KvHandle`.
#[jsg_macros::jsg_traced]
pub struct KvSnapshot {
    io: IoSnapshot,
    binding_name: Vec<u8>,
}

/// A binding transfers through a startup snapshot as its channel number, name and headers, as the
/// C++ one does through `snapshotClone()`. One whose channel is not a numbered one belongs to one
/// `IoContext`, and declines.
impl jsg::SnapshotTransfer for KvHandle {
    type Snapshot = KvSnapshot;

    fn can_snapshot(&self) -> bool {
        self.io.can_snapshot()
    }

    fn snapshot(&self) -> KvSnapshot {
        KvSnapshot {
            io: self.io.snapshot(),
            binding_name: self.binding_name.clone(),
        }
    }

    fn restore(snapshot: &KvSnapshot) -> Self {
        Self::new(Io::restore(&snapshot.io), snapshot.binding_name.clone())
    }
}

impl KvHandle {
    fn new(io: Io, binding_name: Vec<u8>) -> Self {
        Self { io, binding_name }
    }

    /// Starts the span of operation `operation`, with the tags every operation has.
    fn start_span(
        &self,
        context: &IoContextRef<'_>,
        name: &'static CStr,
        operation: &'static CStr,
    ) -> jsg::Result<Span> {
        let span = Span::start(context, name)?;
        span.set_tag(c"db.system.name", c"cloudflare-kv");
        span.set_tag(c"db.operation.name", operation);
        span.set_tag(c"cloudflare.binding.name", self.binding_name.as_slice());
        span.set_tag(c"cloudflare.binding.type", c"KV");
        Ok(span)
    }
}

#[jsg_resource]
impl KvHandle {
    /// `get(name, options, makeMap)`. `makeMap`, if given, makes the `Map` that a bulk `get()`
    /// resolves to of its entries; without it, the entries are the result. It returns a promise,
    /// but as a value, so that what fails before the promise is made throws whatever the flags,
    /// as C++ `get()`, which returns a `kj::OneOf` of promises, throws.
    #[jsg_method]
    fn get<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        name: Name<'s>,
        options: Option<GetOptionsArg<'s>>,
        make_map: Option<v8::Local<'s, v8::Function>>,
    ) -> jsg::Result<v8::Local<'s, v8::Value>> {
        let context = IoContextRef::current(lock)?;
        let span = self.start_span(&context, c"kv_get", c"get")?;
        match name {
            Name::Keys(keys) => {
                let map = self.get_bulk(
                    lock,
                    &context,
                    span,
                    &keys,
                    options,
                    WithMetadata::No,
                    make_map,
                )?;
                Ok(map.into())
            }
            Name::Key(key) => Ok(eval_now(lock, |lock| {
                self.get_single(lock, &context, span, key, options, WithMetadata::No)
            })?
            .into()),
        }
    }

    /// `getWithMetadata(name, options, makeMap)`, with `makeMap` as for `get()`. For one key,
    /// unlike `get()`, what fails before the request is sent throws, as in C++.
    #[jsg_method]
    fn get_with_metadata<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        name: NameWithMetadata<'s>,
        options: Option<GetOptionsArg<'s>>,
        make_map: Option<v8::Local<'s, v8::Function>>,
    ) -> jsg::Result<v8::Local<'s, v8::Value>> {
        let context = IoContextRef::current(lock)?;
        let span = self.start_span(&context, c"kv_getWithMetadata", c"get")?;
        match name {
            NameWithMetadata::Keys(keys) => {
                let map = self.get_bulk(
                    lock,
                    &context,
                    span,
                    &keys,
                    options,
                    WithMetadata::Yes,
                    make_map,
                )?;
                Ok(map.into())
            }
            NameWithMetadata::Key(key) => Ok(self
                .get_single(lock, &context, span, key, options, WithMetadata::Yes)?
                .into()),
        }
    }

    /// `list(options)`.
    #[jsg_method]
    fn list<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        options: Option<ListOptions>,
    ) -> jsg::Result<v8::Local<'s, v8::Promise>> {
        eval_now(lock, |lock| {
            let context = IoContextRef::current(lock)?;
            let span = self.start_span(&context, c"kv_list", c"list")?;
            let mut limit = None;
            let mut prefix = None;
            let mut cursor = None;
            if let Some(options) = options {
                if let Some(l) = options.limit {
                    span.set_tag(c"cloudflare.kv.query.limit", l);
                    limit = Some(l);
                }
                if let NullOrUndefined::Some(p) = options.prefix {
                    let p = p.wtf8(lock);
                    span.set_tag(c"cloudflare.kv.query.prefix", p.as_slice());
                    prefix = Some(p);
                }
                if let NullOrUndefined::Some(c) = options.cursor {
                    let c = c.wtf8(lock);
                    span.set_tag(c"cloudflare.kv.query.cursor", c.as_slice());
                    cursor = Some(c);
                }
            }
            let response = self.io.list(
                lock,
                &context,
                &span,
                limit,
                prefix.as_deref(),
                cursor.as_deref(),
            )?;
            let data = SpanData {
                span: context.add_object(span)?,
            };
            context.then(lock, response, data, finish_list)
        })
    }

    /// `put(name, body, options)`.
    #[jsg_method]
    fn put<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        name: Key<'s>,
        body: PutBody<'s>,
        options: Option<PutOptions>,
    ) -> jsg::Result<v8::Local<'s, v8::Promise>> {
        eval_now(lock, |lock| {
            let key = wtf8(lock, *name);
            validate_key_name("PUT", &key)?;
            let context = IoContextRef::current(lock)?;
            let span = self.start_span(&context, c"kv_put", c"put")?;
            span.set_tag(c"cloudflare.kv.query.keys", key.as_slice());
            span.set_tag(c"cloudflare.kv.query.keys.count", 1_i64);

            let mut expiration = None;
            let mut expiration_ttl = None;
            let mut metadata = None;
            if let Some(options) = options {
                if let Some(e) = options.expiration {
                    span.set_tag(c"cloudflare.kv.query.expiration", e);
                    expiration = Some(e);
                }
                if let Some(ttl) = options.expiration_ttl {
                    span.set_tag(c"cloudflare.kv.query.expiration_ttl", ttl);
                    expiration_ttl = Some(ttl);
                }
                if let NullOrUndefined::Some(m) = options.metadata {
                    let m = m.as_local(lock);
                    metadata = Some(jsg::json::stringify(lock, m)?);
                    span.set_tag(c"cloudflare.kv.query.metadata", true);
                }
            }

            let body = match body {
                PutBody::String(text) => (*text).into(),
                PutBody::Object(object) => object.into(),
            };
            self.io.put(
                lock,
                &context,
                span,
                &key,
                expiration,
                expiration_ttl,
                metadata.as_deref(),
                body,
            )
        })
    }

    /// `delete(name)`.
    #[jsg_method(name = "delete")]
    fn delete<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        name: Key<'s>,
    ) -> jsg::Result<v8::Local<'s, v8::Promise>> {
        eval_now(lock, |lock| {
            let key = wtf8(lock, *name);
            validate_key_name("DELETE", &key)?;
            let context = IoContextRef::current(lock)?;
            let span = self.start_span(&context, c"kv_delete", c"delete")?;
            span.set_tag(c"cloudflare.kv.query.keys", key.as_slice());
            span.set_tag(c"cloudflare.kv.query.keys.count", 1_i64);
            self.io.delete(lock, &context, span, &key)
        })
    }

    /// `deleteBulk(...args)`: calls the `delete` RPC method of the binding's channel with the
    /// arguments as they are, and returns the call's `JsRpcPromise`.
    #[jsg_method]
    fn delete_bulk<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        args: jsg::Arguments<v8::Local<'s, v8::Value>>,
    ) -> jsg::Result<v8::Local<'s, v8::Value>> {
        let fetcher = self.io.new_fetcher(lock)?;
        fetcher.get(lock).call_rpc_method(lock, "delete", &args)
    }
}

/// Whether a `getWithMetadata()` asked for the value.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum WithMetadata {
    No,
    Yes,
}

jsg::jsg_traced_unchecked!(WithMetadata);

impl KvHandle {
    /// `get()` or `getWithMetadata()` of one key, as C++ `getWithMetadataImpl()`. The span is
    /// `KvIo`'s alone, so it ends once the response's headers have arrived.
    fn get_single<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        context: &IoContextRef<'s>,
        span: Span,
        key: Key<'s>,
        options: Option<GetOptionsArg<'s>>,
        with_metadata: WithMetadata,
    ) -> jsg::Result<v8::Local<'s, v8::Promise>> {
        let key = wtf8(lock, *key);
        validate_key_name("GET", &key)?;
        span.set_tag(c"cloudflare.kv.query.keys", key.as_slice());
        span.set_tag(c"cloudflare.kv.query.keys.count", 1_i64);
        let mut value_type = None;
        let mut cache_ttl = None;
        match options {
            Some(GetOptionsArg::Type(t)) => {
                let t = wtf8(lock, *t);
                span.set_tag(c"cloudflare.kv.query.type", t.as_slice());
                value_type = Some(t);
            }
            Some(GetOptionsArg::Options(options)) => {
                if let Some(t) = options.r#type {
                    let t = t.wtf8(lock);
                    span.set_tag(c"cloudflare.kv.query.type", t.as_slice());
                    value_type = Some(t);
                }
                if let Some(ttl) = options.cache_ttl {
                    cache_ttl = Some(ttl);
                    span.set_tag(c"cloudflare.kv.query.cache_ttl", ttl);
                }
            }
            None => {}
        }
        let op = match with_metadata {
            WithMetadata::No => KvOpType::GET,
            WithMetadata::Yes => KvOpType::GET_WITH,
        };
        let data = GetData { with_metadata };
        let response = self.io.get(
            lock,
            context,
            span,
            &key,
            cache_ttl,
            op,
            value_type.as_deref(),
        )?;
        context.then(lock, response, data, |lock, _, data, response| {
            finish_get(lock, data, response)
        })
    }

    /// A bulk `get()` or `getWithMetadata()`, as C++ `getBulk()`: a promise for the `Map` that
    /// `make_map` makes of its entries, or, without it, for the entries.
    #[expect(
        clippy::too_many_arguments,
        reason = "the arguments of `get()` and the bulk get's own"
    )]
    fn get_bulk<'s>(
        &self,
        lock: &mut jsg::Lock<'s>,
        context: &IoContextRef<'s>,
        span: Span,
        keys: &[Key<'s>],
        options: Option<GetOptionsArg<'s>>,
        with_metadata: WithMetadata,
        make_map: Option<v8::Local<'s, v8::Function>>,
    ) -> jsg::Result<v8::Local<'s, v8::Promise>> {
        eval_now(lock, |lock| {
            let names: Vec<Vec<u8>> = keys.iter().map(|key| wtf8(lock, **key)).collect();
            let (value_type, cache_ttl) = match options {
                Some(GetOptionsArg::Type(t)) => (Some(wtf8(lock, *t)), None),
                Some(GetOptionsArg::Options(options)) => {
                    (options.r#type.map(|t| t.wtf8(lock)), options.cache_ttl)
                }
                None => (None, None),
            };
            let body = bulk_body(
                lock,
                &names,
                value_type.as_deref(),
                cache_ttl,
                with_metadata,
            )?;

            let mut keys_tag = names.join(&b", "[..]);
            if keys_tag.len() > MAX_KEYS_TAG_LENGTH {
                keys_tag.truncate(MAX_KEYS_TAG_LENGTH - 3);
                keys_tag.extend_from_slice(b"...");
            }
            span.set_tag(c"cloudflare.kv.query.keys", keys_tag.as_slice());
            span.set_tag(c"cloudflare.kv.query.keys.count", count(names.len()));
            if let Some(t) = &value_type {
                span.set_tag(c"cloudflare.kv.query.type", t.as_slice());
            }
            if let Some(ttl) = cache_ttl {
                span.set_tag(c"cloudflare.kv.query.cache_ttl", ttl);
            }

            let response = self.io.get_bulk(lock, context, &span, &body)?;
            let data = BulkData {
                span: SpanData {
                    span: context.add_object(span)?,
                },
                make_map: make_map.map(|make_map| MakeMap(make_map.to_traced_global(lock))),
            };
            context.then(lock, response, data, finish_bulk)
        })
    }
}

/// `f`'s promise, or, if `f` throws, a promise rejected with what it threw, as C++ `evalNow()`
/// makes one.
fn eval_now<'s>(
    lock: &mut jsg::Lock<'s>,
    f: impl FnOnce(&mut jsg::Lock<'s>) -> jsg::Result<v8::Local<'s, v8::Promise>>,
) -> jsg::Result<v8::Local<'s, v8::Promise>> {
    match lock.try_catch(f)? {
        Ok(promise) => Ok(promise),
        Err(exception) => v8::Promise::rejected(lock, exception),
    }
}

/// `string` as C++ JSG converts it to a `kj::String`: WTF-8, a lone surrogate encoded as itself.
fn wtf8(lock: &mut jsg::Lock<'_>, string: v8::Local<'_, v8::String>) -> Vec<u8> {
    let mut bytes = vec![0; string.utf8_length(lock)];
    let written = string.write_utf8(lock, &mut bytes, v8::WriteFlags::None);
    bytes.truncate(written);
    bytes
}

/// The function that makes a bulk `get()`'s `Map`.
struct MakeMap(v8::TracedGlobal<v8::Function>);

impl jsg::Traced for MakeMap {
    fn trace(&self, visitor: &mut v8::GcVisitor) {
        self.0.trace(visitor);
    }
}

/// The body of a bulk `get()`, as C++ `formBulkBodyString()` makes it.
fn bulk_body(
    lock: &mut jsg::Lock<'_>,
    names: &[Vec<u8>],
    value_type: Option<&[u8]>,
    cache_ttl: Option<i32>,
    with_metadata: WithMetadata,
) -> jsg::Result<String> {
    let object = lock.new_object();
    let keys = names
        .iter()
        .map(|name| from_wtf8(lock, name))
        .collect::<jsg::Result<Vec<_>>>()?;
    let keys = v8::Array::with_elements(lock, &keys);
    object.set(lock, "keys", keys.into())?;
    // As in C++, an empty type is no type.
    if let Some(value_type) = value_type.filter(|t| !t.is_empty()) {
        let value = from_wtf8(lock, value_type)?;
        object.set(lock, "type", value)?;
    }
    if with_metadata == WithMetadata::Yes {
        let value = true.to_js(lock)?;
        object.set(lock, "withMetadata", value)?;
    }
    if let Some(ttl) = cache_ttl {
        let value = string(lock, &ttl.to_string())?;
        object.set(lock, "cacheTtl", value)?;
    }
    jsg::json::stringify(lock, object.into())
}

/// What a `get()` of one key needs once its response is read.
#[jsg_macros::jsg_traced]
struct GetData {
    with_metadata: WithMetadata,
}

/// The result of a `get()` of one key whose response is `response`, `{ value, metadata,
/// cacheStatus }` from `KvIo`, its JSON already parsed: the value, or, for `getWithMetadata()`,
/// `{ value, metadata, cacheStatus }`, as C++ `getWithMetadataImpl()` makes them.
fn finish_get<'s>(
    lock: &mut jsg::Lock<'s>,
    data: &GetData,
    response: v8::Local<'s, v8::Value>,
) -> jsg::Result<v8::Local<'s, v8::Value>> {
    let response = v8::Local::<v8::Object>::try_from(response)
        .map_err(|_| jsg::Error::new_internal_error("a get response is an object"))?;
    let value = response.get(lock, "value")?;
    let metadata = response.get(lock, "metadata")?;
    let cache_status = response.get(lock, "cacheStatus")?;
    if data.with_metadata == WithMetadata::No {
        return Ok(value);
    }
    GetWithMetadataResult {
        value: value.to_traced_global(lock),
        metadata: metadata.to_traced_global(lock),
        cache_status: cache_status.to_traced_global(lock),
    }
    .to_js(lock)
}

/// What a `list()` or bulk `get()` needs once its response is read: its span, which the
/// `IoContext` owns until then.
#[jsg_macros::jsg_traced]
struct SpanData {
    span: IoOwned<Span>,
}

impl SpanData {
    fn take_span(&self, lock: &mut jsg::Lock<'_>) -> jsg::Result<Span> {
        self.span
            .take(lock)?
            .ok_or_else(|| jsg::Error::new_internal_error("a KV span is taken once"))
    }
}

/// The result of a `list()` whose response is `response`, `{ listing, cacheStatus }` from `KvIo`,
/// the listing parsed from its JSON, as C++ `parseListMetadata()` makes it, its span tagged and
/// then ended.
fn finish_list<'s>(
    lock: &mut jsg::Lock<'s>,
    _context: &IoContextRef<'s>,
    data: &SpanData,
    response: v8::Local<'s, v8::Value>,
) -> jsg::Result<v8::Local<'s, v8::Value>> {
    let span = data.take_span(lock)?;
    let response = v8::Local::<v8::Object>::try_from(response)
        .map_err(|_| jsg::Error::new_internal_error("a list response is an object"))?;
    let result = response.get(lock, "listing")?;
    let cache_status = response.get(lock, "cacheStatus")?;
    let object = v8::Local::<v8::Object>::try_from(result)
        .map_err(|_| jsg::Error::new_internal_error("a list response is a JSON object"))?;
    let list_complete = object.get(lock, "list_complete")?;
    if let Ok(list_complete) = v8::Local::<v8::Boolean>::try_from(list_complete) {
        span.set_tag(
            c"cloudflare.kv.response.list_complete",
            list_complete.value(),
        );
    }
    let cursor = object.get(lock, "cursor")?;
    if let Ok(cursor) = v8::Local::<v8::String>::try_from(cursor) {
        // C++ tags it through `v8::String::Utf8Value`, which replaces a lone surrogate.
        let mut bytes = vec![0; cursor.utf8_length(lock)];
        let written = cursor.write_utf8(lock, &mut bytes, v8::WriteFlags::ReplaceInvalidUtf8);
        bytes.truncate(written);
        span.set_tag(c"cloudflare.kv.response.cursor", bytes.as_slice());
    }
    let expiration = object.get(lock, "expiration")?;
    if let Ok(expiration) = v8::Local::<v8::Number>::try_from(expiration) {
        #[expect(
            clippy::cast_possible_truncation,
            reason = "as C++ casts the number to an int64_t"
        )]
        let expiration = expiration.value() as i64;
        span.set_tag(c"cloudflare.kv.response.expiration", expiration);
    }
    let keys = object.get(lock, "keys")?;
    if let Ok(keys) = v8::Local::<v8::Array>::try_from(keys) {
        span.set_tag(c"cloudflare.kv.response.returned_rows", count(keys.len()));
        for index in 0..keys.len() {
            let index = u32::try_from(index).unwrap_or(u32::MAX);
            let key = keys.get(lock, index)?;
            let Ok(key) = v8::Local::<v8::Object>::try_from(key) else {
                continue;
            };
            let metadata = key.get(lock, "metadata")?;
            // Parsed from the JavaScript string, as C++ parses it, so that a lone surrogate the
            // listing's JSON escapes stays one.
            if let Ok(text) = v8::Local::<v8::String>::try_from(metadata) {
                let metadata = jsg::json::parse_string(lock, text)?;
                key.set(lock, "metadata", metadata)?;
            }
        }
    }
    object.set(lock, "cacheStatus", cache_status)?;
    Ok(object.into())
}

/// What a bulk `get()` needs once its response is read: its span, and the function that makes
/// its `Map`, if any.
struct BulkData {
    span: SpanData,
    make_map: Option<MakeMap>,
}

impl jsg::Traced for BulkData {
    fn trace(&self, visitor: &mut v8::GcVisitor) {
        self.span.trace(visitor);
        self.make_map.trace(visitor);
    }
}

/// The result of a bulk `get()` whose response is `response`, `{ result }` from `KvIo`, `result`
/// what the response's JSON parses to: the `Map` that `make_map` makes of its entries, or,
/// without it, the entries, as C++ `getBulk()` makes its `Map` of them, its span tagged and then
/// ended. The `Map` is made here rather than in a reaction to a promise for the entries, so that
/// no promise is resolved with the entries, an array, whose `then` a script could define.
fn finish_bulk<'s>(
    lock: &mut jsg::Lock<'s>,
    _context: &IoContextRef<'s>,
    data: &BulkData,
    response: v8::Local<'s, v8::Value>,
) -> jsg::Result<v8::Local<'s, v8::Value>> {
    let span = data.span.take_span(lock)?;
    let response = v8::Local::<v8::Object>::try_from(response)
        .map_err(|_| jsg::Error::new_internal_error("a bulk get response is an object"))?;
    let result = response.get(lock, "result")?;
    let mut entries = Vec::new();
    if let Ok(object) = v8::Local::<v8::Object>::try_from(result) {
        // C++'s names: an array's `length` is one.
        for name in object.own_non_index_property_names(lock)? {
            let value = object.get_by_name(lock, name.into())?;
            let entry = v8::Array::with_elements(lock, &[name.into(), value]);
            entries.push(entry.into());
        }
        span.set_tag(
            c"cloudflare.kv.response.returned_rows",
            count(entries.len()),
        );
    }
    drop(span);
    let entries: v8::Local<'s, v8::Value> = v8::Array::with_elements(lock, &entries).into();
    match &data.make_map {
        Some(make_map) => {
            let make_map = make_map.0.as_local(lock);
            make_map.call(lock, None, &[entries])
        }
        None => Ok(entries),
    }
}

/// Fails for a key KV refuses, as C++ `validateKeyName()`.
fn validate_key_name(method: &str, key: &[u8]) -> jsg::Result<()> {
    match key {
        b"" => Err(jsg::Error::new_type_error("Key name cannot be empty.")),
        b"." => Err(jsg::Error::new_type_error(
            "\".\" is not allowed as a key name.",
        )),
        b".." => Err(jsg::Error::new_type_error(
            "\"..\" is not allowed as a key name.",
        )),
        key if key.len() > MAX_KEY_LENGTH => Err(jsg::Error::new_error(format!(
            "KV {method} failed: 414 UTF-8 encoded length of {} exceeds key length limit of \
             {MAX_KEY_LENGTH}.",
            key.len()
        ))),
        _ => Ok(()),
    }
}

/// A JavaScript string of `bytes`, decoded as UTF-8 as C++ `js.str()` decodes a `kj::String`, so
/// WTF-8's lone surrogate becomes replacement characters.
fn from_wtf8<'s>(lock: &mut jsg::Lock<'s>, bytes: &[u8]) -> jsg::Result<v8::Local<'s, v8::Value>> {
    v8::String::new_from_utf8(lock, bytes)
        .map(Into::into)
        .ok_or_else(jsg::Error::invalid_string_length)
}

fn string<'s>(lock: &mut jsg::Lock<'s>, text: &str) -> jsg::Result<v8::Local<'s, v8::Value>> {
    v8::String::new_from_str(lock, text)
        .map(Into::into)
        .ok_or_else(jsg::Error::invalid_string_length)
}

/// A count, as the `int64_t` C++ tags it as.
fn count(count: usize) -> i64 {
    i64::try_from(count).unwrap_or(i64::MAX)
}
