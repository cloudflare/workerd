// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "kv-io.h"

#include "system-streams.h"

#include <workerd/api/http.h>
#include <workerd/io/features.h>
#include <workerd/io/io-context.h>
#include <workerd/util/http-util.h>
#include <workerd/util/mimetype.h>

#include <kj/compat/http.h>
#include <kj/encoding.h>

namespace workerd::api {

namespace {

constexpr auto FLPROD_405_HEADER = "CF-KV-FLPROD-405"_kj;

void checkForErrorStatus(kj::StringPtr method, const kj::HttpClient::Response& response) {
  if (response.statusCode < 200 || response.statusCode >= 300) {
    // Manually construct exception so that we can incorporate method and status into the text
    // that JavaScript sees.
    kj::throwException(kj::Exception(kj::Exception::Type::FAILED, __FILE__, __LINE__,
        kj::str(JSG_EXCEPTION(Error) ": KV ", method, " failed: ", response.statusCode, ' ',
            response.statusText)));
  }
}

struct UploadCanceler final: public kj::Refcounted {
  kj::Canceler canceler;
  bool completed = false;
};

// Sink for a put() body of unknown length. Destroying such a body reads as a clean end of it, and
// abort() cannot say otherwise on every transport. So unless the body completes, this cancels the
// request before the body goes away, to keep KV from storing part of a value as the whole one.
class UnsizedPutBody final: public WritableStreamSink {
 public:
  UnsizedPutBody(kj::Own<WritableStreamSink> inner, kj::Own<UploadCanceler> upload)
      : upload(kj::mv(upload)),
        inner(kj::mv(inner)) {}

  ~UnsizedPutBody() noexcept(false) {
    if (!upload->completed) upload->canceler.cancel("KV put() body did not complete");
  }

  kj::Promise<void> write(kj::ArrayPtr<const byte> buffer) override {
    return inner->write(buffer);
  }
  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const byte>> pieces) override {
    return inner->write(pieces);
  }
  bool tryWriteSync(kj::ArrayPtr<const byte> buffer) override {
    return inner->tryWriteSync(buffer);
  }
  bool tryWriteSync(kj::ArrayPtr<const kj::ArrayPtr<const byte>> pieces) override {
    return inner->tryWriteSync(pieces);
  }
  kj::Promise<void> end() override {
    upload->completed = true;
    return inner->end();
  }
  kj::Maybe<kj::Promise<DeferredProxy<void>>> tryPumpFrom(
      kj::Ptr<ReadableStreamSource> input, bool end) override {
    KJ_IF_SOME(pump, inner->tryPumpFrom(kj::mv(input), end)) {
      return pump.then([upload = kj::addRef(*upload)](DeferredProxy<void> deferred) mutable {
        deferred.proxyTask = deferred.proxyTask.then(
            [upload = kj::mv(upload)]() mutable { upload->completed = true; });
        return deferred;
      });
    }
    return kj::none;
  }
  kj::Promise<kj::Exception> whenWriteDisconnected() override {
    return inner->whenWriteDisconnected();
  }
  StreamEncoding disownEncodingResponsibility() override {
    return inner->disownEncodingResponsibility();
  }
  void abort(kj::Exception reason) override {
    upload->canceler.cancel(reason);
    inner->abort(kj::mv(reason));
  }

 private:
  kj::Own<UploadCanceler> upload;
  kj::Own<WritableStreamSink> inner;
};

// A URL on KV's fake host, with the path `path` and the query parameters `query`, in order.
kj::String fakeHostUrl(kj::Vector<kj::String> path, kj::Vector<kj::Url::QueryParam> query) {
  kj::Url url;
  url.scheme = kj::str("https");
  url.host = kj::str("fake-host");
  url.path = kj::mv(path);
  url.query = kj::mv(query);
  return url.toString(kj::Url::Context::HTTP_PROXY_REQUEST);
}

}  // namespace

kj::Own<kj::HttpClient> KvIo::getHttpClient(IoContext& context,
    kj::HttpHeaders& headers,
    LimitEnforcer::KvOpType op,
    kj::StringPtr url,
    TraceContext& traceContext) const {
  // Check if we've hit KV usage limits. (This will throw if we have.)
  context.getLimitEnforcer().newKvRequest(op);

  auto client = channel.getHttpClient(context, traceContext);

  headers.addPtrPtr(FLPROD_405_HEADER, url);
  for (const auto& header: additionalHeaders->get()) {
    headers.add(kj::str(header.name), kj::str(header.value));
  }

  return client;
}

KvIo::SentRequest KvIo::sendGet(IoContext& context,
    kj::String key,
    kj::Maybe<int> cacheTtl,
    LimitEnforcer::KvOpType op,
    TraceContext& traceContext) const {
  kj::Vector<kj::String> path;
  path.add(kj::mv(key));
  kj::Vector<kj::Url::QueryParam> query;
  query.add(kj::Url::QueryParam{kj::str("urlencoded"), kj::str("true")});
  KJ_IF_SOME(ttl, cacheTtl) {
    query.add(kj::Url::QueryParam{kj::str("cache_ttl"), kj::str(ttl)});
  }
  auto url = fakeHostUrl(kj::mv(path), kj::mv(query));

  auto headers = kj::HttpHeaders(context.getHeaderTable());
  auto client = getHttpClient(context, headers, op, url, traceContext);

  auto request = client->request(kj::HttpMethod::GET, url, headers);
  return SentRequest{
    .client = kj::mv(client),
    .response = kj::mv(request.response),
  };
}

kj::OneOf<KvIo::GetResponse, jsg::Promise<KvIo::GetResponse>> KvIo::readGetResponse(jsg::Lock& js,
    IoContext& context,
    kj::Own<kj::HttpClient> client,
    kj::HttpClient::Response response,
    kj::Maybe<kj::StringPtr> type,
    TraceContext& traceContext) {
  auto cacheStatus =
      response.headers->get(context.getHeaderIds().cfCacheStatus).map([&](kj::StringPtr cs) {
    traceContext.setTag("cloudflare.kv.response.cache_status"_kjc, cs);
    return kj::str(cs);
  });

  if (response.statusCode == 404 || response.statusCode == 410) {
    return GetResponse{
      .value = kj::none,
      .metadata = kj::none,
      .cacheStatus = kj::mv(cacheStatus),
    };
  }

  checkForErrorStatus("GET", response);

  auto metaheader = response.headers->get(context.getHeaderIds().cfKvMetadata);
  kj::Maybe<kj::String> maybeMeta;
  KJ_IF_SOME(m, metaheader) {
    traceContext.setTag("cloudflare.kv.response.metadata"_kjc, true);
    maybeMeta = kj::str(m);
  }

  auto typeName = type.orDefault("text");

  auto stream = newSystemStream(response.body.attach(kj::mv(client)),
      getContentEncoding(
          context, *response.headers, Response::BodyEncoding::AUTO, FeatureFlags::get(js)));

  KJ_IF_SOME(size, stream->tryGetLength(StreamEncoding::IDENTITY)) {
    traceContext.setTag("cloudflare.kv.response.size"_kjc, static_cast<int64_t>(size));
  }
  // This method always returns a single result, but this attribute should be consistent with getBulk
  traceContext.setTag("cloudflare.kv.response.returned_rows"_kjc, static_cast<int64_t>(1));

  if (typeName == "stream") {
    return js.resolvedPromise(GetResponse{
      .value = GetValue(JsReadableStream::create(js, context, kj::mv(stream))),
      .metadata = kj::mv(maybeMeta),
      .cacheStatus = kj::mv(cacheStatus),
    });
  } else if (typeName == "text" || typeName == "json") {
    // NOTE: In theory we should be using awaitIoLegacy() here since ReadableStreamSource is
    //   supposed to handle pending events on its own, but we also know that the HTTP client
    //   backing a KV namespace is never implemented in local JavaScript, so whatever.
    return context.awaitIo(js,
        stream->readAllText(context.getLimitEnforcer().getBufferingLimit()).attach(kj::mv(stream)),
        [maybeMeta = kj::mv(maybeMeta), cacheStatus = kj::mv(cacheStatus)](
            jsg::Lock&, kj::String text) mutable {
      return GetResponse{
        .value = GetValue(kj::mv(text)),
        .metadata = kj::mv(maybeMeta),
        .cacheStatus = kj::mv(cacheStatus),
      };
    });
  } else if (typeName == "arrayBuffer") {
    return context.awaitIo(js,
        stream->readAllBytes(context.getLimitEnforcer().getBufferingLimit()).attach(kj::mv(stream)),
        [maybeMeta = kj::mv(maybeMeta), cacheStatus = kj::mv(cacheStatus)](
            jsg::Lock&, kj::Array<byte> bytes) mutable {
      return GetResponse{
        .value = GetValue(kj::mv(bytes)),
        .metadata = kj::mv(maybeMeta),
        .cacheStatus = kj::mv(cacheStatus),
      };
    });
  } else {
    JSG_FAIL_REQUIRE(TypeError,
        "Unknown response type. Possible types are \"text\", \"arrayBuffer\", "
        "\"json\", and \"stream\".");
  }
}

kj::Promise<kj::String> KvIo::sendGetBulk(
    IoContext& context, kj::String body, TraceContext& traceContext) const {
  kj::Vector<kj::String> path;
  path.add(kj::str("bulk"));
  path.add(kj::str("get"));

  kj::Maybe<uint64_t> expectedBodySize = static_cast<uint64_t>(body.size());
  auto headers = kj::HttpHeaders(context.getHeaderTable());
  headers.set(kj::HttpHeaderId::CONTENT_TYPE, MimeType::JSON.toString());

  auto urlStr = fakeHostUrl(kj::mv(path), {});

  auto client =
      getHttpClient(context, headers, LimitEnforcer::KvOpType::GET_BULK, urlStr, traceContext);

  return context.waitForOutputLocks().then(
      [client = kj::mv(client), urlStr = kj::mv(urlStr), headers = kj::mv(headers),
          expectedBodySize, supportedBody = kj::mv(body)]() mutable {
    auto innerReq = client->request(kj::HttpMethod::POST, urlStr, headers, expectedBodySize);
    auto req = attachToRequest(kj::mv(innerReq), kj::Rc<kj::HttpClient>(kj::mv(client)));

    kj::Promise<void> writePromise = nullptr;
    writePromise = req.body->write(supportedBody.asBytes()).attach(kj::mv(supportedBody));

    return writePromise.attach(kj::mv(req.body)).then([resp = kj::mv(req.response)]() mutable {
      return resp.then([](kj::HttpClient::Response&& response) mutable {
        checkForErrorStatus("GET_BULK", response);
        return response.body->readAllText().attach(kj::mv(response.body));
      });
    });
  });
}

KvIo::SentRequest KvIo::sendList(IoContext& context,
    kj::Maybe<int> limit,
    kj::Maybe<kj::String> prefix,
    kj::Maybe<kj::String> cursor,
    TraceContext& traceContext) const {
  kj::Vector<kj::Url::QueryParam> query;
  KJ_IF_SOME(l, limit) {
    if (l > 0) {
      query.add(kj::Url::QueryParam{kj::str("key_count_limit"), kj::str(l)});
    }
  }
  KJ_IF_SOME(p, prefix) {
    query.add(kj::Url::QueryParam{kj::str("prefix"), kj::mv(p)});
  }
  KJ_IF_SOME(c, cursor) {
    query.add(kj::Url::QueryParam{kj::str("cursor"), kj::mv(c)});
  }
  auto url = fakeHostUrl({}, kj::mv(query));

  auto headers = kj::HttpHeaders(context.getHeaderTable());
  auto client = getHttpClient(context, headers, LimitEnforcer::KvOpType::LIST, url, traceContext);

  auto request = client->request(kj::HttpMethod::GET, url, headers);
  return SentRequest{
    .client = kj::mv(client),
    .response = kj::mv(request.response),
  };
}

KvIo::ListBody KvIo::readListResponse(jsg::Lock& js,
    IoContext& context,
    kj::Own<kj::HttpClient> client,
    kj::HttpClient::Response response,
    TraceContext& traceContext) {
  checkForErrorStatus("GET", response);

  kj::Maybe<kj::String> cacheStatus = [&]() -> kj::Maybe<kj::String> {
    KJ_IF_SOME(cs, response.headers->get(context.getHeaderIds().cfCacheStatus)) {
      traceContext.setTag("cloudflare.kv.response.cache_status"_kjc, cs);
      return kj::str(cs);
    }
    return kj::none;
  }();

  auto stream = newSystemStream(response.body.attach(kj::mv(client)),
      getContentEncoding(
          context, *response.headers, Response::BodyEncoding::AUTO, FeatureFlags::get(js)));

  KJ_IF_SOME(size, stream->tryGetLength(StreamEncoding::IDENTITY)) {
    traceContext.setTag("cloudflare.kv.response.size"_kjc, static_cast<int64_t>(size));
  }

  return ListBody{
    .text =
        stream->readAllText(context.getLimitEnforcer().getBufferingLimit()).attach(kj::mv(stream)),
    .cacheStatus = kj::mv(cacheStatus),
  };
}

jsg::Promise<void> KvIo::put(jsg::Lock& js,
    IoContext& context,
    kj::String key,
    kj::Maybe<int> expiration,
    kj::Maybe<int> expirationTtl,
    kj::Maybe<kj::String> metadata,
    PutValue value,
    TraceContext& traceContext) const {
  kj::Maybe<uint64_t> expectedBodySize;
  KJ_SWITCH_ONEOF(value) {
    KJ_CASE_ONEOF(text, kj::String) {
      expectedBodySize = static_cast<uint64_t>(text.size());
      traceContext.setTag("cloudflare.kv.query.value_type"_kjc, "text"_kjc);
    }
    KJ_CASE_ONEOF(data, kj::Array<byte>) {
      expectedBodySize = static_cast<uint64_t>(data.size());
      traceContext.setTag("cloudflare.kv.query.value_type"_kjc, "ArrayBuffer"_kjc);
    }
    KJ_CASE_ONEOF(stream, JsReadableStream) {
      expectedBodySize = stream.tryGetLength(js, StreamEncoding::IDENTITY);
      traceContext.setTag("cloudflare.kv.query.value_type"_kjc, "ReadableStream"_kjc);
    }
  }
  KJ_IF_SOME(bodySize, expectedBodySize) {
    traceContext.setTag("cloudflare.kv.query.payload.size"_kjc, static_cast<int64_t>(bodySize));
  }

  kj::Vector<kj::String> path;
  path.add(kj::mv(key));
  kj::Vector<kj::Url::QueryParam> query;
  query.add(kj::Url::QueryParam{kj::str("urlencoded"), kj::str("true")});
  KJ_IF_SOME(e, expiration) {
    query.add(kj::Url::QueryParam{kj::str("expiration"), kj::str(e)});
  }
  KJ_IF_SOME(ttl, expirationTtl) {
    query.add(kj::Url::QueryParam{kj::str("expiration_ttl"), kj::str(ttl)});
  }
  auto url = fakeHostUrl(kj::mv(path), kj::mv(query));

  kj::HttpHeaders headers(context.getHeaderTable());
  KJ_IF_SOME(json, metadata) {
    headers.set(context.getHeaderIds().cfKvMetadata, kj::mv(json));
  }
  if (value.is<kj::String>()) {
    headers.setPtr(kj::HttpHeaderId::CONTENT_TYPE, MimeType::PLAINTEXT_STRING);
  }

  auto client = getHttpClient(context, headers, LimitEnforcer::KvOpType::PUT, url, traceContext);

  auto promise = context.waitForOutputLocks().then(
      [weakContext = context.getWeakRef(), client = kj::mv(client), urlStr = kj::mv(url),
          headers = kj::mv(headers), expectedBodySize, supportedBody = kj::mv(value)]() mutable {
    auto innerReq = client->request(kj::HttpMethod::PUT, urlStr, headers, expectedBodySize);
    auto req = attachToRequest(kj::mv(innerReq), kj::Rc<kj::HttpClient>(kj::mv(client)));

    kj::Promise<void> writePromise = nullptr;
    auto response = kj::mv(req.response);
    KJ_SWITCH_ONEOF(supportedBody) {
      KJ_CASE_ONEOF(text, kj::String) {
        writePromise = req.body->write(text.asBytes()).attach(kj::mv(text));
      }
      KJ_CASE_ONEOF(data, kj::Array<byte>) {
        writePromise = req.body->write(data).attach(kj::mv(data));
      }
      KJ_CASE_ONEOF(stream, JsReadableStream) {
        auto& context = KJ_REQUIRE_NONNULL(
            weakContext->tryGet(), "IoContext destroyed before KV put body was written");
        auto dest = newSystemStream(kj::mv(req.body), StreamEncoding::IDENTITY, context);
        if (expectedBodySize == kj::none) {
          auto upload = kj::refcounted<UploadCanceler>();
          response = upload->canceler.wrap(kj::mv(response)).attach(kj::addRef(*upload));
          dest = kj::heap<UnsizedPutBody>(kj::mv(dest), kj::mv(upload));
        }
        writePromise =
            context.run([dest = kj::mv(dest), stream = kj::mv(stream)](jsg::Lock& js) mutable {
          return IoContext::current().waitForDeferredProxy(
              stream.pumpTo(js, kj::mv(dest), EndStream::YES));
        });
      }
    }

    return writePromise.attach(kj::mv(req.body)).then([resp = kj::mv(response)]() mutable {
      return resp.then([](kj::HttpClient::Response&& response) mutable {
        checkForErrorStatus("PUT", response);

        // Read and discard response body, otherwise we might burn the HTTP connection.
        return response.body->readAllBytes().attach(kj::mv(response.body)).ignoreResult();
      });
    });
  });

  return context.awaitIo(js, kj::mv(promise));
}

jsg::Promise<void> KvIo::delete_(
    jsg::Lock& js, IoContext& context, kj::StringPtr key, TraceContext& traceContext) const {
  // Built by hand rather than with fakeHostUrl(), as the C++ binding always built it, so that the
  // bytes on the wire stay the same.
  auto url = kj::str("https://fake-host/", kj::encodeUriComponent(key), "?urlencoded=true");
  kj::HttpHeaders headers(context.getHeaderTable());

  auto client = getHttpClient(context, headers, LimitEnforcer::KvOpType::DELETE, url, traceContext);

  auto promise = context.waitForOutputLocks().then(
      [client = kj::mv(client), urlStr = kj::mv(url), headers = kj::mv(headers)]() mutable {
    return client->request(kj::HttpMethod::DELETE, urlStr, headers, static_cast<uint64_t>(0))
        .response
        .then([](kj::HttpClient::Response&& response) mutable {
      checkForErrorStatus("DELETE", response);
    }).attach(kj::mv(client));
  });

  return context.awaitIo(js, kj::mv(promise));
}

ServiceStub KvIo::newServiceStub(jsg::Lock& js) const {
  return channel.newServiceStub(js);
}

jsg::Ref<Fetcher> KvIo::newFetcher(jsg::Lock& js) const {
  return channel.newFetcher(js);
}

kj::Maybe<KvIo> KvIo::tryCloneForSnapshot() const {
  KJ_IF_SOME(number, channel.tryGetNumber()) {
    return KvIo(BindingChannel(number), additionalHeaders.addRef());
  }
  return kj::none;
}

}  // namespace workerd::api
