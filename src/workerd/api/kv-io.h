// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/api/binding-channel.h>
#include <workerd/api/js-readable-stream.h>
#include <workerd/io/io-context.h>
#include <workerd/io/limit-enforcer.h>
#include <workerd/io/trace.h>
#include <workerd/jsg/jsg.h>

#include <kj/compat/http.h>

namespace workerd::api {

// A header that every request of a KV binding carries besides the ones KV's protocol needs.
struct KvAdditionalHeader {
  kj::String name;
  kj::String value;

  JSG_MEMORY_INFO(KvAdditionalHeader) {
    tracker.trackField("name", name);
    tracker.trackField("value", value);
  }
};

// The additional headers of a KV binding, which never change once made, so that copies of the
// binding made for a startup snapshot share them, whichever thread makes the copy.
class KvAdditionalHeaders final: public kj::AtomicRefcounted {
 public:
  explicit KvAdditionalHeaders(kj::Array<KvAdditionalHeader> headers): headers(kj::mv(headers)) {}

  kj::ArrayPtr<const KvAdditionalHeader> get() const {
    return headers;
  }

 private:
  const kj::Array<KvAdditionalHeader> headers;
};

// A KV operation's span, shared between the binding, which tags it with the request it makes and
// what it makes of the response, and KvIo, which tags it with what the response says. It ends
// when the last reference is dropped, which must happen in the IoContext of the operation, on its
// thread: a holder on the JavaScript heap, such as a promise continuation, holds its reference
// through an IoOwn (IoContext::addObject()), so that the IoContext drops it if it ends first.
class KvSpan final: public kj::Refcounted {
 public:
  explicit KvSpan(TraceContext traceContext): traceContext(kj::mv(traceContext)) {}

  TraceContext traceContext;
};

// The I/O half of a KV binding: builds KV's requests from an operation's arguments, sends them on
// the binding's channel and returns what the service answered. Checking arguments, the span tags
// that describe a request, but for put()'s value, and turning a response into JavaScript values
// are the caller's.
//
// Each method checks the KV usage limit for its operation, opens a client on the channel and tags
// the operation's span with what the response says. get(), list() and getBulk() keep their
// reference to the span until they are done with the response: get() until the response's
// headers have arrived, list() and getBulk() until its body has been read.
//
// get(), list() and getBulk() take the caller's `convert`, which turns the response into the
// promise's result, and call it where the C++ KV binding turned the response into its result
// before KvIo, so that its promises settle on the same microtasks as they did.
class KvIo {
 public:
  KvIo(BindingChannel channel, kj::Array<KvAdditionalHeader> additionalHeaders)
      : KvIo(kj::mv(channel), kj::arc<KvAdditionalHeaders>(kj::mv(additionalHeaders))) {}
  KvIo(BindingChannel channel, kj::Arc<KvAdditionalHeaders> additionalHeaders)
      : channel(kj::mv(channel)),
        additionalHeaders(kj::mv(additionalHeaders)) {}

  // A value read, as text for the types "text" and "json".
  using GetValue = kj::OneOf<kj::String, kj::Array<byte>, JsReadableStream>;

  struct GetResponse {
    // kj::none when the key does not exist.
    kj::Maybe<GetValue> value;
    // The value's metadata, as JSON.
    kj::Maybe<kj::String> metadata;
    kj::Maybe<kj::String> cacheStatus;

    void visitForGc(jsg::GcVisitor& visitor) {
      KJ_IF_SOME(v, value) {
        KJ_IF_SOME(stream, v.tryGet<JsReadableStream>()) {
          visitor.visit(stream);
        }
      }
    }
  };

  // What `convert(js, response)` returns, the result of a get(), list() or getBulk() that takes
  // it.
  template <typename Convert, typename Response>
  using Converted = kj::Decay<decltype(kj::instance<Convert&>()(
      kj::instance<jsg::Lock&>(), kj::instance<Response>()))>;

  // Reads the value at `key`. `type` is "text" (the default), "json", "arrayBuffer" or "stream";
  // any other type throws a TypeError once the service has answered that the key exists.
  // `convert` runs in the continuation of the response's headers for a key that does not exist,
  // and otherwise in a reaction to the promise of the value.
  template <typename Convert>
  jsg::Promise<Converted<Convert, GetResponse>> get(jsg::Lock& js,
      IoContext& context,
      kj::String key,
      kj::Maybe<int> cacheTtl,
      LimitEnforcer::KvOpType op,
      kj::Maybe<kj::String> type,
      kj::Rc<KvSpan> span,
      Convert convert) const;

  struct BulkGetResponse {
    // The service's JSON object of results, keyed by key.
    kj::String text;
  };

  // Reads several values at once. `body` is the JSON request body naming the keys. `convert` runs
  // in the continuation of the response's body.
  template <typename Convert>
  jsg::Promise<Converted<Convert, BulkGetResponse>> getBulk(jsg::Lock& js,
      IoContext& context,
      kj::String body,
      kj::Rc<KvSpan> span,
      Convert convert) const;

  struct ListResponse {
    // The service's JSON listing.
    kj::String text;
    kj::Maybe<kj::String> cacheStatus;
  };

  // Lists the keys starting with `prefix`, from `cursor` on. A `limit` that is not positive asks
  // for the service's default number of keys. `convert` runs in the continuation of the response's
  // body.
  template <typename Convert>
  jsg::Promise<Converted<Convert, ListResponse>> list(jsg::Lock& js,
      IoContext& context,
      kj::Maybe<int> limit,
      kj::Maybe<kj::String> prefix,
      kj::Maybe<kj::String> cursor,
      kj::Rc<KvSpan> span,
      Convert convert) const;

  // A value to write. An array's bytes must not alias a JavaScript buffer: the write runs after
  // the isolate lock is released.
  using PutValue = kj::OneOf<kj::String, kj::Array<byte>, JsReadableStream>;

  // Writes `value` at `key`, expiring at the time `expiration` (seconds since the epoch) or
  // `expirationTtl` seconds from now. `metadata` is the value's metadata as JSON. Tags the span
  // with the value's type and, when known, its size.
  jsg::Promise<void> put(jsg::Lock& js,
      IoContext& context,
      kj::String key,
      kj::Maybe<int> expiration,
      kj::Maybe<int> expirationTtl,
      kj::Maybe<kj::String> metadata,
      PutValue value,
      TraceContext& traceContext) const;

  jsg::Promise<void> delete_(
      jsg::Lock& js, IoContext& context, kj::StringPtr key, TraceContext& traceContext) const;

  // A service stub on the binding's channel, for calling the service's RPC methods.
  ServiceStub newServiceStub(jsg::Lock& js) const;

  // A service stub on the binding's channel as the C++ Fetcher, for KvHandle's Rust FFI.
  jsg::Ref<Fetcher> newFetcher(jsg::Lock& js) const;

  // A copy for a startup snapshot, when the channel is a numbered one. It shares the additional
  // headers.
  kj::Maybe<KvIo> tryCloneForSnapshot() const;

  // The channel's number, if it is a numbered one, and the headers every request carries: what a
  // startup snapshot keeps of a Rust KvHandle's KvIo.
  kj::Maybe<uint> tryGetChannelNumber() const {
    return channel.tryGetNumber();
  }
  kj::ArrayPtr<const KvAdditionalHeader> getAdditionalHeaders() const {
    return additionalHeaders->get();
  }

  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
    tracker.trackField("additionalHeaders", additionalHeaders->get());
  }

 private:
  BindingChannel channel;
  kj::Arc<KvAdditionalHeaders> additionalHeaders;

  // A request sent, and the client it was sent on, which must outlive the response.
  struct SentRequest {
    kj::Own<kj::HttpClient> client;
    kj::Promise<kj::HttpClient::Response> response;
  };

  // The halves of get() around the continuation of the response's headers: sendGet() sends the
  // request, and readGetResponse() tags the span with what the response says and returns the
  // response of a key that does not exist, or the promise of the value's.
  SentRequest sendGet(IoContext& context,
      kj::String key,
      kj::Maybe<int> cacheTtl,
      LimitEnforcer::KvOpType op,
      TraceContext& traceContext) const;
  static kj::OneOf<GetResponse, jsg::Promise<GetResponse>> readGetResponse(jsg::Lock& js,
      IoContext& context,
      kj::Own<kj::HttpClient> client,
      kj::HttpClient::Response response,
      kj::Maybe<kj::StringPtr> type,
      TraceContext& traceContext);

  // getBulk()'s request, sent once the output locks are released, and the promise of its
  // response's body.
  kj::Promise<kj::String> sendGetBulk(
      IoContext& context, kj::String body, TraceContext& traceContext) const;

  // The body of a list() response being read, and the cache status the response's headers say.
  struct ListBody {
    kj::Promise<kj::String> text;
    kj::Maybe<kj::String> cacheStatus;
  };

  // The halves of list() around the continuation of the response's headers, as get()'s.
  SentRequest sendList(IoContext& context,
      kj::Maybe<int> limit,
      kj::Maybe<kj::String> prefix,
      kj::Maybe<kj::String> cursor,
      TraceContext& traceContext) const;
  static ListBody readListResponse(jsg::Lock& js,
      IoContext& context,
      kj::Own<kj::HttpClient> client,
      kj::HttpClient::Response response,
      TraceContext& traceContext);

  // Checks the usage limit for `op`, opens a client on the channel and adds the headers every
  // request carries to `headers`. `url` is added by reference, so it must outlive `headers`' use;
  // the binding's additional headers are copied, so a request sent later does not depend on this
  // KvIo outliving it.
  kj::Own<kj::HttpClient> getHttpClient(IoContext& context,
      kj::HttpHeaders& headers,
      LimitEnforcer::KvOpType op,
      kj::StringPtr url,
      TraceContext& traceContext) const;
};

template <typename Convert>
jsg::Promise<KvIo::Converted<Convert, KvIo::GetResponse>> KvIo::get(jsg::Lock& js,
    IoContext& context,
    kj::String key,
    kj::Maybe<int> cacheTtl,
    LimitEnforcer::KvOpType op,
    kj::Maybe<kj::String> type,
    kj::Rc<KvSpan> span,
    Convert convert) const {
  using Result = Converted<Convert, GetResponse>;
  auto request = sendGet(context, kj::mv(key), cacheTtl, op, span->traceContext);
  return context.awaitIo(js, kj::mv(request.response),
      [&context, type = kj::mv(type), client = kj::mv(request.client), span = kj::mv(span),
          convert = kj::mv(convert)](
          jsg::Lock& js, kj::HttpClient::Response&& response) mutable -> jsg::Promise<Result> {
    KJ_SWITCH_ONEOF(readGetResponse(
                        js, context, kj::mv(client), kj::mv(response), type, span->traceContext)) {
      KJ_CASE_ONEOF(missing, GetResponse) {
        return js.resolvedPromise(convert(js, kj::mv(missing)));
      }
      KJ_CASE_ONEOF(value, jsg::Promise<GetResponse>) {
        return value.then(js, kj::mv(convert));
      }
    }
    KJ_UNREACHABLE;
  });
}

template <typename Convert>
jsg::Promise<KvIo::Converted<Convert, KvIo::BulkGetResponse>> KvIo::getBulk(jsg::Lock& js,
    IoContext& context,
    kj::String body,
    kj::Rc<KvSpan> span,
    Convert convert) const {
  auto text = sendGetBulk(context, kj::mv(body), span->traceContext);
  return context.awaitIo(js, kj::mv(text),
      [span = kj::mv(span), convert = kj::mv(convert)](jsg::Lock& js, kj::String text) mutable {
    span->traceContext.setTag("cloudflare.kv.response.size"_kjc, static_cast<int64_t>(text.size()));
    return convert(js, BulkGetResponse{.text = kj::mv(text)});
  });
}

template <typename Convert>
jsg::Promise<KvIo::Converted<Convert, KvIo::ListResponse>> KvIo::list(jsg::Lock& js,
    IoContext& context,
    kj::Maybe<int> limit,
    kj::Maybe<kj::String> prefix,
    kj::Maybe<kj::String> cursor,
    kj::Rc<KvSpan> span,
    Convert convert) const {
  using Result = Converted<Convert, ListResponse>;
  auto request = sendList(context, limit, kj::mv(prefix), kj::mv(cursor), span->traceContext);
  return context.awaitIo(js, kj::mv(request.response),
      [&context, client = kj::mv(request.client), span = kj::mv(span), convert = kj::mv(convert)](
          jsg::Lock& js, kj::HttpClient::Response&& response) mutable -> jsg::Promise<Result> {
    auto body = readListResponse(js, context, kj::mv(client), kj::mv(response), span->traceContext);
    return context.awaitIo(js, kj::mv(body.text),
        [cacheStatus = kj::mv(body.cacheStatus), span = kj::mv(span), convert = kj::mv(convert)](
            jsg::Lock& js, kj::String text) mutable {
      return convert(js,
          ListResponse{
            .text = kj::mv(text),
            .cacheStatus = kj::mv(cacheStatus),
          });
    });
  });
}

}  // namespace workerd::api
