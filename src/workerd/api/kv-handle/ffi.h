// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

// The shims through which the Rust KvHandle (ffi.rs) sends KV's requests through C++ KvIo and
// tags the operation's KvSpan. KvHandle checks arguments and turns responses into the values its
// methods resolve to; everything about HTTP, headers, streams and URLs stays in KvIo. The shims
// parse a response's JSON from its C++ string, as KvNamespace does, so that it is not copied out
// to Rust first.
//
// Every function that takes an isolate takes the isolate of the caller's lock, locked by this
// thread with a context entered and a HandleScope open, and handles in that scope. Each of those
// runs its C++ in jsg_cpp::callCpp() and returns false, with an exception pending, if it threw. One
// that takes an `ioContextId` finds the IoContext with io_context::currentWithId(), so it fails
// unless that IoContext is the current one.
//
// These are C++ API code, like KvIo, not shims of Rust JSG: they use C++ JSG as KvNamespace does,
// so the C++ JSG allowlist of src/rust/jsg does not check them (src/rust/jsg/safety.md, rule 3).
//
// TODO(cleanup): remove once KvIo and KvSpan are ported to Rust.

#include <workerd/api/kv-io.h>
#include <workerd/rust/jsg-cpp/jsg-cpp.h>

#include <rust/cxx.h>

#include <cstdint>

namespace workerd::api::kv_handle {

namespace jsg_cpp = ::workerd::rust::jsg_cpp;

// The operation a get counts as, by a name in this namespace, which the bridge declares it by as a
// shared enum.
using KvOpType = LimitEnforcer::KvOpType;

// A string literal as Rust passes it: its bytes with its NUL. It must live as long as the process,
// since a span keeps its tag keys without copying them.
using Literal = ::rust::Slice<const uint8_t>;

// Bytes that are copied: a key, or a tag's value.
using Bytes = ::rust::Slice<const uint8_t>;

// A header that a startup snapshot keeps of a binding, which the bridge declares as a shared
// struct.
struct KvHeader;

// A new span of the current request named `name`, as IoContext::makeUserTraceSpan() makes it.
kj::Rc<KvSpan> kv_span_start(uint64_t ioContextId, Literal name);

// span.traceContext.setTag(key, value). Rust's `&T` of an opaque type is interior-mutable, so the
// setters take the span as const.
void kv_span_set_tag_bool(const KvSpan& span, Literal key, bool value);
void kv_span_set_tag_int(const KvSpan& span, Literal key, int64_t value);
void kv_span_set_tag_bytes(const KvSpan& span, Literal key, Bytes value);

// io.get(), with `result` set to a promise for `{ value, metadata, cacheStatus }`, an object with
// a null prototype: the value as a string, ArrayBuffer or ReadableStream, or, for the type "json",
// what it parses to, or null for a missing key; what the metadata parses to, or null; and the
// cache status, or null. JSON is parsed from the response's C++ string, as KvNamespace parses it.
bool kv_io_get(v8::Isolate* isolate,
    const KvIo& io,
    uint64_t ioContextId,
    kj::Rc<KvSpan> span,
    Bytes key,
    kj::Maybe<int32_t> cacheTtl,
    KvOpType op,
    kj::Maybe<Bytes> type,
    jsg_cpp::MaybeLocal& result);

// io.getBulk(), with `result` set to a promise for `{ result }`, an object with a null prototype:
// what the response's JSON parses to.
bool kv_io_get_bulk(v8::Isolate* isolate,
    const KvIo& io,
    uint64_t ioContextId,
    kj::Rc<KvSpan> span,
    ::rust::Str body,
    jsg_cpp::MaybeLocal& result);

// io.list(), with `result` set to a promise for `{ listing, cacheStatus }`, an object with a null
// prototype: what the response's JSON parses to, and the cache status, a string or null.
bool kv_io_list(v8::Isolate* isolate,
    const KvIo& io,
    uint64_t ioContextId,
    kj::Rc<KvSpan> span,
    kj::Maybe<int32_t> limit,
    kj::Maybe<Bytes> prefix,
    kj::Maybe<Bytes> cursor,
    jsg_cpp::MaybeLocal& result);

// io.put() of `body`, a string or an object, unwrapped as KvNamespace::put() unwraps it, with
// `result` set to a promise for its completion. `span` must be the only reference to the span,
// which IoContext::attachSpans() keeps until that promise settles.
bool kv_io_put(v8::Isolate* isolate,
    const KvIo& io,
    uint64_t ioContextId,
    kj::Rc<KvSpan> span,
    Bytes key,
    kj::Maybe<int32_t> expiration,
    kj::Maybe<int32_t> expirationTtl,
    kj::Maybe<::rust::Str> metadata,
    jsg_cpp::Local body,
    jsg_cpp::MaybeLocal& result);

// io.newFetcher(js), with `result` set to it: a Fetcher on the binding's channel, through which
// Rust calls the channel's RPC methods.
bool kv_io_new_fetcher(
    v8::Isolate* isolate, const KvIo& io, kj::Maybe<kj::Own<jsg_cpp::CppRef>>& result);

// io.delete_(), with `result` set to a promise for its completion, the span kept as for put.
bool kv_io_delete(v8::Isolate* isolate,
    const KvIo& io,
    uint64_t ioContextId,
    kj::Rc<KvSpan> span,
    Bytes key,
    jsg_cpp::MaybeLocal& result);

// What a startup snapshot keeps of `io`. kv_io_channel() returns false if its channel is not a
// numbered one, and otherwise true, with `channel` set to the channel's number; kv_io_headers()
// copies its additional headers.
bool kv_io_channel(const KvIo& io, uint32_t& channel);
::rust::Vec<KvHeader> kv_io_headers(const KvIo& io);

// A KvIo on numbered channel `channel` that sends `headers` with every request.
kj::Own<KvIo> kv_io_restore(uint32_t channel, ::rust::Slice<const KvHeader> headers);

}  // namespace workerd::api::kv_handle
