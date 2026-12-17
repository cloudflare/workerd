// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "ffi.h"

#include "kv-handle.h"

#include <workerd/api/http.h>
#include <workerd/api/kv-handle/ffi.rs.h>
#include <workerd/api/streams/readable.h>
#include <workerd/io/io-context.h>
#include <workerd/io/io-context/current-with-id.h>

namespace workerd::api {

jsg::JsValue newKvHandle(jsg::Lock& js,
    kj::StringPtr bindingName,
    kj::Array<KvAdditionalHeader> additionalHeaders,
    BindingChannel channel) {
  auto io = kj::heap<KvIo>(kj::mv(channel), kj::mv(additionalHeaders));
  auto name = bindingName.asBytes();
  auto created = kv_handle::kv_handle_new(
      js.v8Isolate, kj::mv(io), ::rust::Slice<const uint8_t>(name.begin(), name.size()));
  v8::Local<v8::Value> wrapper;
  if (!::workerd::rust::jsg::maybe_local_from_ffi<v8::Value>(kj::mv(created)).ToLocal(&wrapper)) {
    throw jsg::JsExceptionThrown();
  }
  return jsg::JsValue(wrapper);
}

}  // namespace workerd::api

namespace workerd::api::kv_handle {

namespace {

using ::workerd::rust::jsg::local_from_ffi;
using ::workerd::rust::jsg::maybe_local_to_ffi;

// Wraps a `Literal` without copying it.
kj::ConstString wrapLiteral(Literal bytes) {
  KJ_ASSERT(bytes.size() > 0 && bytes.back() == '\0', "the literal is not NUL-terminated");
  return kj::ConstString(reinterpret_cast<const char*>(bytes.data()), bytes.size() - 1,
      kj::NullArrayDisposer::instance);
}

kj::String toString(Bytes bytes) {
  return kj::heapString(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

kj::Maybe<kj::String> toString(kj::Maybe<::rust::Str> str) {
  return str.map([](::rust::Str s) { return kj::heapString(s.data(), s.size()); });
}

kj::Maybe<kj::String> toString(kj::Maybe<Bytes> bytes) {
  return bytes.map([](Bytes b) { return toString(b); });
}

kj::Maybe<int> toInt(kj::Maybe<int32_t> value) {
  return value.map([](int32_t v) -> int { return v; });
}

jsg::JsValue stringOrNull(jsg::Lock& js, kj::Maybe<kj::String>& str) {
  KJ_IF_SOME(s, str) {
    return js.str(s);
  }
  return js.null();
}

// What the JSON `json` parses to, or null; parsed from the C++ string, as KvNamespace parses it.
jsg::JsValue parsedOrNull(jsg::Lock& js, kj::Maybe<kj::String>& json) {
  KJ_IF_SOME(j, json) {
    return jsg::JsValue::fromJson(js, j);
  }
  return js.null();
}

// Lets JsReadableStream::jsgWrap() and jsgTryUnwrap() convert a stream without the isolate's
// TypeWrapper, which only JSG callbacks are given, through the TypeHandler that the isolate
// registers for ReadableStream whichever streams implementation is in use.
struct LegacyStreamWrapper {
  const jsg::TypeHandler<jsg::Ref<ReadableStream>>& handler;

  explicit LegacyStreamWrapper(jsg::Lock& js)
      : handler(KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<ReadableStream>>(),
            "ReadableStream is missing from the isolate's types")) {}

  v8::Local<v8::Value> wrap(jsg::Lock& js,
      v8::Local<v8::Context>,
      kj::Maybe<v8::Local<v8::Object>>,
      jsg::Ref<ReadableStream> stream) {
    return handler.wrap(js, kj::mv(stream));
  }

  kj::Maybe<jsg::Ref<ReadableStream>> tryUnwrap(jsg::Lock& js,
      v8::Local<v8::Context>,
      v8::Local<v8::Value> handle,
      jsg::Ref<ReadableStream>*,
      kj::Maybe<v8::Local<v8::Object>>) {
    return handler.tryUnwrap(js, handle);
  }
};

jsg::JsValue streamToJs(jsg::Lock& js, JsReadableStream stream) {
  LegacyStreamWrapper wrapper(js);
  return jsg::JsValue(
      JsReadableStream::jsgWrap(wrapper, js, js.v8Context(), kj::none, kj::mv(stream)));
}

// The value KvNamespace::put() writes for `body`, as its `PutSupportedTypes` unwraps it: a
// string as text, then, for an object, a buffer's bytes or a stream, and otherwise the object
// coerced to a string, which put() refuses.
KvIo::PutValue toPutValue(jsg::Lock& js, v8::Local<v8::Value> body) {
  if (body->IsString()) {
    return jsg::JsString(body.As<v8::String>()).toString(js);
  }
  // Copied, as KvNamespace::put() copies the bytes it unwraps: KvIo::put() writes them after the
  // isolate lock is released.
  if (body->IsArrayBufferView()) {
    return kj::heapArray(jsg::asBytes(body.As<v8::ArrayBufferView>()).asPtr());
  } else if (body->IsArrayBuffer()) {
    return kj::heapArray(jsg::asBytes(body.As<v8::ArrayBuffer>()).asPtr());
  } else if (body->IsSharedArrayBuffer()) {
    return kj::heapArray(jsg::asBytes(body.As<v8::SharedArrayBuffer>()).asPtr());
  }
  LegacyStreamWrapper wrapper(js);
  KJ_IF_SOME(stream, JsReadableStream::jsgTryUnwrap(wrapper, js, js.v8Context(), body, kj::none)) {
    return kj::mv(stream);
  }
  // Coerced, as a union with a string coerces what matches none of its other types, which may
  // run JavaScript and throw.
  static_cast<void>(jsg::JsValue(body).toJsString(js));
  JSG_FAIL_REQUIRE(TypeError,
      "KV put() accepts only strings, ArrayBuffers, ArrayBufferViews, and "
      "ReadableStreams as values.");
}

// `promise`, holding the span until it settles, as IoContext::attachSpans() holds it. `span`
// must be the only reference to it, as a put's or a delete's is: Rust hands its own over.
jsg::Promise<void> attachSpan(
    jsg::Lock& js, IoContext& context, jsg::Promise<void> promise, kj::Rc<KvSpan> span) {
  KJ_REQUIRE(!span->isShared(), "a KV span attached to a promise has no other reference");
  return context.attachSpans(js, kj::mv(promise), kj::mv(span->traceContext));
}

template <typename T>
jsg_cpp::MaybeLocal toFfi(jsg::Lock& js, jsg::Promise<T> promise) {
  return maybe_local_to_ffi(v8::MaybeLocal<v8::Value>(promise.consumeHandle(js)));
}

// A record of `keys` and `values`, which a shim's promise resolves with: an object with a null
// prototype, so that resolving a promise with it finds no `then`, which a script could define on
// Array.prototype or Object.prototype for an array or a plain object.
template <size_t n>
jsg::Value record(jsg::Lock& js, kj::StringPtr (&keys)[n], jsg::JsValue (&values)[n]) {
  return js.v8Ref(v8::Local<v8::Value>(js.objNoProto(keys, values)));
}

}  // namespace

kj::Rc<KvSpan> kv_span_start(uint64_t ioContextId, Literal name) {
  auto& context = io_context::currentWithId(ioContextId);
  return kj::rc<KvSpan>(context.makeUserTraceSpan(wrapLiteral(name)));
}

void kv_span_set_tag_bool(const KvSpan& span, Literal key, bool value) {
  const_cast<KvSpan&>(span).traceContext.setTag(wrapLiteral(key), value);
}

void kv_span_set_tag_int(const KvSpan& span, Literal key, int64_t value) {
  const_cast<KvSpan&>(span).traceContext.setTag(wrapLiteral(key), value);
}

void kv_span_set_tag_bytes(const KvSpan& span, Literal key, Bytes value) {
  const_cast<KvSpan&>(span).traceContext.setTag(wrapLiteral(key), toString(value));
}

bool kv_io_get(v8::Isolate* isolate,
    const KvIo& io,
    uint64_t ioContextId,
    kj::Rc<KvSpan> span,
    Bytes key,
    kj::Maybe<int32_t> cacheTtl,
    KvOpType op,
    kj::Maybe<Bytes> type,
    jsg_cpp::MaybeLocal& result) {
  return jsg_cpp::callCpp(isolate, [&](jsg::Lock& js) {
    auto& context = io_context::currentWithId(ioContextId);
    auto valueType = toString(type);
    auto isJson = kj::Maybe<kj::StringPtr>(valueType).orDefault("text") == "json";
    // Converted in a reaction of the shim's own rather than in KvIo's, which settles get() as near
    // to where the C++ binding settles it as the Rust side's own steps allow (kv-parity-test).
    auto promise = io.get(js, context, toString(key), toInt(cacheTtl), op, kj::mv(valueType),
                         kj::mv(span), [](jsg::Lock&, KvIo::GetResponse response) {
      return kj::mv(response);
    }).then(js, [isJson](jsg::Lock& js, KvIo::GetResponse response) -> jsg::Value {
      jsg::JsValue value = js.null();
      KJ_IF_SOME(v, response.value) {
        KJ_SWITCH_ONEOF(v) {
          KJ_CASE_ONEOF(text, kj::String) {
            value = isJson ? jsg::JsValue::fromJson(js, text) : jsg::JsValue(js.str(text));
          }
          KJ_CASE_ONEOF(bytes, kj::Array<byte>) {
            value = jsg::JsArrayBuffer::create(js, bytes);
          }
          KJ_CASE_ONEOF(stream, JsReadableStream) {
            value = streamToJs(js, kj::mv(stream));
          }
        }
      }
      // Parsed for get() too, which discards it, as KvNamespace parses it.
      auto metadata = parsedOrNull(js, response.metadata);
      kj::StringPtr keys[] = {"value"_kj, "metadata"_kj, "cacheStatus"_kj};
      jsg::JsValue values[] = {value, metadata, stringOrNull(js, response.cacheStatus)};
      return record(js, keys, values);
    });
    result = toFfi(js, kj::mv(promise));
  });
}

bool kv_io_get_bulk(v8::Isolate* isolate,
    const KvIo& io,
    uint64_t ioContextId,
    kj::Rc<KvSpan> span,
    ::rust::Str body,
    jsg_cpp::MaybeLocal& result) {
  return jsg_cpp::callCpp(isolate, [&](jsg::Lock& js) {
    auto& context = io_context::currentWithId(ioContextId);
    // Converted in a reaction of the shim's own, as get()'s, which settles a bulk get() where the
    // C++ binding settles it.
    auto promise = io.getBulk(js, context, kj::heapString(body.data(), body.size()), kj::mv(span),
                         [](jsg::Lock&, KvIo::BulkGetResponse response) {
      return kj::mv(response);
    }).then(js, [](jsg::Lock& js, KvIo::BulkGetResponse response) -> jsg::Value {
      kj::StringPtr keys[] = {"result"_kj};
      jsg::JsValue values[] = {jsg::JsValue::fromJson(js, response.text)};
      return record(js, keys, values);
    });
    result = toFfi(js, kj::mv(promise));
  });
}

bool kv_io_list(v8::Isolate* isolate,
    const KvIo& io,
    uint64_t ioContextId,
    kj::Rc<KvSpan> span,
    kj::Maybe<int32_t> limit,
    kj::Maybe<Bytes> prefix,
    kj::Maybe<Bytes> cursor,
    jsg_cpp::MaybeLocal& result) {
  return jsg_cpp::callCpp(isolate, [&](jsg::Lock& js) {
    auto& context = io_context::currentWithId(ioContextId);
    // Converted in KvIo's continuation, which settles list() where the C++ binding settles it.
    auto promise = io.list(js, context, toInt(limit), toString(prefix), toString(cursor),
        kj::mv(span), [](jsg::Lock& js, KvIo::ListResponse response) -> jsg::Value {
      kj::StringPtr keys[] = {"listing"_kj, "cacheStatus"_kj};
      jsg::JsValue values[] = {
        jsg::JsValue::fromJson(js, response.text), stringOrNull(js, response.cacheStatus)};
      return record(js, keys, values);
    });
    result = toFfi(js, kj::mv(promise));
  });
}

bool kv_io_put(v8::Isolate* isolate,
    const KvIo& io,
    uint64_t ioContextId,
    kj::Rc<KvSpan> span,
    Bytes key,
    kj::Maybe<int32_t> expiration,
    kj::Maybe<int32_t> expirationTtl,
    kj::Maybe<::rust::Str> metadata,
    jsg_cpp::Local body,
    jsg_cpp::MaybeLocal& result) {
  return jsg_cpp::callCpp(isolate, [&](jsg::Lock& js) {
    auto& context = io_context::currentWithId(ioContextId);
    auto value = toPutValue(js, local_from_ffi<v8::Value>(kj::mv(body)));
    auto promise = io.put(js, context, toString(key), toInt(expiration), toInt(expirationTtl),
        toString(metadata), kj::mv(value), span->traceContext);
    result = toFfi(js, attachSpan(js, context, kj::mv(promise), kj::mv(span)));
  });
}

bool kv_io_new_fetcher(
    v8::Isolate* isolate, const KvIo& io, kj::Maybe<kj::Own<jsg_cpp::CppRef>>& result) {
  return jsg_cpp::callCppForRef<Fetcher>(
      isolate, result, [&](jsg::Lock& js) -> jsg::Ref<Fetcher> { return io.newFetcher(js); });
}

bool kv_io_delete(v8::Isolate* isolate,
    const KvIo& io,
    uint64_t ioContextId,
    kj::Rc<KvSpan> span,
    Bytes key,
    jsg_cpp::MaybeLocal& result) {
  return jsg_cpp::callCpp(isolate, [&](jsg::Lock& js) {
    auto& context = io_context::currentWithId(ioContextId);
    auto promise = io.delete_(js, context, toString(key), span->traceContext);
    result = toFfi(js, attachSpan(js, context, kj::mv(promise), kj::mv(span)));
  });
}

bool kv_io_channel(const KvIo& io, uint32_t& channel) {
  KJ_IF_SOME(number, io.tryGetChannelNumber()) {
    channel = number;
    return true;
  }
  return false;
}

::rust::Vec<KvHeader> kv_io_headers(const KvIo& io) {
  auto toBytes = [](kj::StringPtr str) {
    ::rust::Vec<uint8_t> bytes;
    bytes.reserve(str.size());
    for (auto byte: str.asBytes()) {
      bytes.push_back(byte);
    }
    return bytes;
  };
  ::rust::Vec<KvHeader> headers;
  auto additionalHeaders = io.getAdditionalHeaders();
  headers.reserve(additionalHeaders.size());
  for (const auto& header: additionalHeaders) {
    headers.push_back(KvHeader{
      .name = toBytes(header.name),
      .value = toBytes(header.value),
    });
  }
  return headers;
}

kj::Own<KvIo> kv_io_restore(uint32_t channel, ::rust::Slice<const KvHeader> headers) {
  auto toString = [](const ::rust::Vec<uint8_t>& bytes) {
    return kj::heapString(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  };
  auto additionalHeaders = KJ_MAP(header, headers) {
    return KvAdditionalHeader{
      .name = toString(header.name),
      .value = toString(header.value),
    };
  };
  return kj::heap<KvIo>(BindingChannel(channel), kj::mv(additionalHeaders));
}

}  // namespace workerd::api::kv_handle
