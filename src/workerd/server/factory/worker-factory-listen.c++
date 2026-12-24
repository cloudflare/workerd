// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The listeners' shims: the Rust rewriter's edits applied to kj headers, a response whose
// headers are edited on the way out, the `ConnectResponse` of a raw TCP socket, a UDP flow as a
// `DatagramChannel` for `connect()` events, and whether listeners pass methods outside kj's list
// (the OTHER_HTTP_METHODS autogate). Also the in-process host's: headers rekeyed between the
// host's header table and the factory's.

#include "worker-factory-impl.h"

#include <workerd/api/sockets.h>
#include <workerd/rust/worker/bridge.h>
#include <workerd/util/autogate.h>
#include <workerd/util/stream-utils.h>
#include <workerd/util/strings.h>
#include <workerd/util/websocket-error-handler.h>

#include <kj/compat/http.h>

using namespace kj_rs;

namespace workerd::server {

namespace {

// Only traceparent can be unindexed (see buildHeaderTable()).
struct Edit {
  kj::Maybe<kj::HttpHeaderId> id;
  kj::String name;
  kj::Maybe<kj::String> value;

  // The result borrows the edit's strings.
  void apply(kj::HttpHeaders& headers) const {
    KJ_IF_SOME(header, id) {
      KJ_IF_SOME(v, value) {
        headers.setPtr(header, v);
      } else {
        headers.unset(header);
      }
      return;
    }

    // kj can't unset by name. Copy everything except the values this edit replaces.
    auto filtered = headers.cloneShallow();
    filtered.clear();
    headers.forEach([&](kj::StringPtr key, kj::StringPtr v) {
      if (!strcaseeq(key, name)) filtered.addPtrPtr(key, v);
    });
    filtered.takeOwnership(kj::mv(headers));
    KJ_IF_SOME(v, value) {
      filtered.addPtrPtr(name, v);
    }
    headers = kj::mv(filtered);
  }
};

kj::Array<Edit> resolveEdits(
    const kj::HttpHeaderTable& table, ::rust::Slice<const HeaderEdit> edits) {
  return KJ_MAP(edit, edits) -> Edit {
    auto name = kj::str(edit.name);
    auto id = table.stringToId(name);
    KJ_REQUIRE(id != kj::none || strcaseeq(name, "traceparent"_kj),
        "header is not in the header table", name);
    return Edit{
      .id = id,
      .name = kj::mv(name),
      .value = edit.value.map([](const ::rust::String& value) { return kj::str(value); }),
    };
  };
}

// A response applying a socket's or external server's `injectResponseHeaders` before forwarding
// to the response it wraps.
class RewritingResponse final: public kj::HttpService::Response {
 public:
  RewritingResponse(kj::HttpService::Response& inner, kj::Array<Edit> edits)
      : inner(inner),
        edits(kj::mv(edits)) {}

  kj::Own<kj::AsyncOutputStream> send(uint statusCode,
      kj::StringPtr statusText,
      const kj::HttpHeaders& headers,
      kj::Maybe<uint64_t> expectedBodySize = kj::none) override {
    return inner.send(statusCode, statusText, rewrite(headers), expectedBodySize);
  }

  kj::Own<kj::WebSocket> acceptWebSocket(const kj::HttpHeaders& headers) override {
    return inner.acceptWebSocket(rewrite(headers));
  }

 private:
  kj::HttpService::Response& inner;
  kj::Array<Edit> edits;

  kj::HttpHeaders rewrite(const kj::HttpHeaders& headers) {
    auto rewritten = headers.cloneShallow();
    for (auto& edit: edits) {
      edit.apply(rewritten);
    }
    return rewritten;
  }
};

// The user Worker's answer to a request for a remote image, sent only if
// `should_block_image_response` lets it through, else replaced by a 403 whose body `finish()`
// writes.
class ImageFilterResponse final: public kj::HttpService::Response {
 public:
  explicit ImageFilterResponse(kj::HttpService::Response& inner): inner(inner) {}

  kj::Own<kj::AsyncOutputStream> send(uint statusCode,
      kj::StringPtr statusText,
      const kj::HttpHeaders& headers,
      kj::Maybe<uint64_t> expectedBodySize = kj::none) override {
    auto type = headers.get(kj::HttpHeaderId::CONTENT_TYPE).orDefault(""_kj);
    if (!should_block_image_response(
            static_cast<uint16_t>(statusCode), type.asBytes().as<Rust>())) {
      return inner.send(statusCode, statusText, headers, expectedBodySize);
    }
    auto blocked = headers.cloneShallow();
    blocked.clear();
    blocked.setPtr(kj::HttpHeaderId::CONTENT_TYPE, "text/plain;charset=UTF-8");
    body = inner.send(403, "Forbidden", blocked, BLOCKED.size());
    return newNullOutputStream();
  }

  kj::Own<kj::WebSocket> acceptWebSocket(const kj::HttpHeaders& headers) override {
    return inner.acceptWebSocket(headers);
  }

  kj::Promise<void> finish() {
    KJ_IF_SOME(out, body) {
      co_await out->write(BLOCKED.asBytes());
    }
  }

 private:
  static constexpr kj::StringPtr BLOCKED = "Blocked"_kj;
  kj::HttpService::Response& inner;
  kj::Maybe<kj::Own<kj::AsyncOutputStream>> body;
};

// The connect() answer of a raw TCP connection: there is no HTTP response to write.
class NullConnectResponse final: public kj::HttpService::ConnectResponse {
 public:
  void accept(uint statusCode, kj::StringPtr statusText, const kj::HttpHeaders& headers) override {}
  kj::Own<kj::AsyncOutputStream> reject(uint statusCode,
      kj::StringPtr statusText,
      const kj::HttpHeaders& headers,
      kj::Maybe<uint64_t> expectedBodySize = kj::none) override {
    return newNullOutputStream();
  }
};

// A copy of `headers` keyed by `table`, which may not be the table `headers` were built with. A
// `kj::HttpHeaderId` belongs to one table, and code on either side of a host channel may look a
// header up by its id, which fails on headers keyed by another table.
kj::HttpHeaders rekey(const kj::HttpHeaderTable& table, const kj::HttpHeaders& headers) {
  kj::HttpHeaders rekeyed(table);
  headers.forEach(
      [&](kj::StringPtr name, kj::StringPtr value) { rekeyed.add(kj::str(name), kj::str(value)); });
  return rekeyed;
}

const kj::HttpHeaderTable& hostHeaderTable(const WorkerFactory& factory) {
  return KJ_REQUIRE_NONNULL(factory.getImpl().options->hostHeaderTable,
      "the factory has no host header table to rekey headers into");
}

// A host's response, for a worker of the server: headers are rekeyed on the way out.
class HostResponse final: public kj::HttpService::Response {
 public:
  HostResponse(kj::HttpService::Response& inner, const kj::HttpHeaderTable& table)
      : inner(inner),
        table(table) {}

  kj::Own<kj::AsyncOutputStream> send(uint statusCode,
      kj::StringPtr statusText,
      const kj::HttpHeaders& headers,
      kj::Maybe<uint64_t> expectedBodySize = kj::none) override {
    return inner.send(statusCode, statusText, rekey(table, headers), expectedBodySize);
  }

  kj::Own<kj::WebSocket> acceptWebSocket(const kj::HttpHeaders& headers) override {
    return inner.acceptWebSocket(rekey(table, headers));
  }

 private:
  kj::HttpService::Response& inner;
  const kj::HttpHeaderTable& table;
};

// A host's `connect()` response, for a worker of the server: headers are rekeyed on the way out.
class HostConnectResponse final: public kj::HttpService::ConnectResponse {
 public:
  HostConnectResponse(kj::HttpService::ConnectResponse& inner, const kj::HttpHeaderTable& table)
      : inner(inner),
        table(table) {}

  void accept(uint statusCode, kj::StringPtr statusText, const kj::HttpHeaders& headers) override {
    inner.accept(statusCode, statusText, rekey(table, headers));
  }

  kj::Own<kj::AsyncOutputStream> reject(uint statusCode,
      kj::StringPtr statusText,
      const kj::HttpHeaders& headers,
      kj::Maybe<uint64_t> expectedBodySize = kj::none) override {
    return inner.reject(statusCode, statusText, rekey(table, headers), expectedBodySize);
  }

 private:
  kj::HttpService::ConnectResponse& inner;
  const kj::HttpHeaderTable& table;
};

// A Rust UDP flow as the DatagramChannel of a UdpConnectCustomEvent.
class UdpFlowChannel final: public DatagramChannel {
 public:
  explicit UdpFlowChannel(::rust::Box<UdpFlow> flow): flow(kj::mv(flow)) {}

  kj::Promise<kj::Maybe<kj::Array<kj::byte>>> receive() override {
    auto datagram = co_await flow->receive();
    if (datagram.ended) co_return kj::none;
    co_return datagram.data.as<KjCopy>();
  }

  kj::Promise<void> send(kj::ArrayPtr<const kj::byte> datagram) override {
    co_await flow->send(datagram.as<Rust>());
  }

  void close() override {
    flow->close();
  }

 private:
  ::rust::Box<UdpFlow> flow;
};

class UdpEgressChannel final: public DatagramChannel {
 public:
  explicit UdpEgressChannel(::rust::Box<UdpEgress> socket): socket(kj::mv(socket)) {}
  kj::Promise<kj::Maybe<kj::Array<kj::byte>>> receive() override {
    auto datagram = co_await socket->udp_receive();
    co_return datagram.data.as<KjCopy>();
  }
  kj::Promise<void> send(kj::ArrayPtr<const kj::byte> datagram) override {
    co_await socket->udp_send(datagram.as<Rust>());
  }

 private:
  ::rust::Box<UdpEgress> socket;
};

}  // namespace

kj::Own<kj::HttpHeaders> edit_headers(const kj::HttpHeaderTable& table,
    const kj::HttpHeaders& headers,
    kj::Maybe<RequestMetadata&> traceSource,
    ::rust::Slice<const HeaderEdit> edits,
    ::rust::Slice<const HeaderEdit> injected) {
  auto edited = kj::heap(headers.clone());
  KJ_IF_SOME(metadata, traceSource) {
    KJ_IF_SOME(context, metadata.userSpanParent.toSpanContext()) {
      KJ_IF_SOME(value, context.toTraceparent()) {
        edited->addPtr("traceparent"_kj, kj::mv(value));
      }
    }
  }
  for (auto slice: {edits, injected}) {
    for (auto& edit: resolveEdits(table, slice)) {
      edit.apply(*edited);
      if (edit.id == kj::none) edited->takeOwnership(kj::mv(edit.name));
      KJ_IF_SOME(value, edit.value) {
        edited->takeOwnership(kj::mv(value));
      }
    }
  }
  return edited;
}

kj::Own<kj::HttpService::Response> new_rewriting_response(kj::HttpService::Response& inner,
    const kj::HttpHeaderTable& table,
    ::rust::Slice<const HeaderEdit> edits) {
  return kj::heap<RewritingResponse>(inner, resolveEdits(table, edits));
}

kj::Own<kj::HttpService::Response> new_image_filter_response(kj::HttpService::Response& inner) {
  return kj::heap<ImageFilterResponse>(inner);
}

kj::Promise<void> image_filter_finish(kj::HttpService::Response& response) {
  return kj::downcast<ImageFilterResponse>(response).finish();
}

kj::Own<kj::HttpService::ConnectResponse> new_null_connect_response() {
  return kj::heap<NullConnectResponse>();
}

kj::Own<kj::HttpHeaders> host_request_headers(
    const WorkerFactory& factory, const kj::HttpHeaders& headers) {
  return kj::heap(rekey(factory_header_table(factory), headers));
}

kj::Own<kj::HttpService::Response> new_host_response(
    const WorkerFactory& factory, kj::HttpService::Response& inner) {
  return kj::heap<HostResponse>(inner, hostHeaderTable(factory));
}

kj::Own<kj::HttpService::ConnectResponse> new_host_connect_response(
    const WorkerFactory& factory, kj::HttpService::ConnectResponse& inner) {
  return kj::heap<HostConnectResponse>(inner, hostHeaderTable(factory));
}

kj::Own<kj::WebSocketErrorHandler> new_jsgify_websocket_errors() {
  return kj::heap<JsgifyWebSocketErrors>();
}

bool other_http_methods_enabled() {
  return util::Autogate::isEnabled(util::AutogateKey::OTHER_HTTP_METHODS);
}

kj::Own<WorkerInterface::CustomEvent> new_udp_connect_event(
    ::rust::Str address, ::rust::Box<UdpFlow> flow) {
  auto channel = kj::heap<UdpFlowChannel>(kj::mv(flow));
  return kj::heap<api::UdpConnectCustomEvent>(kj::str(address), *channel).attach(kj::mv(channel));
}

bool is_udp_egress(WorkerInterface::CustomEvent& event) {
  return event.getType() == api::UdpEgressCustomEvent::EVENT_TYPE;
}

::rust::String udp_egress_host(WorkerInterface::CustomEvent& event) {
  KJ_REQUIRE(is_udp_egress(event));
  return ::rust::String(static_cast<api::UdpEgressCustomEvent&>(event).getHost().cStr());
}

kj::Promise<rust::worker::CustomEventResult> complete_udp_egress(
    kj::Own<WorkerInterface::CustomEvent> event, ::rust::Box<UdpEgress> socket) {
  KJ_REQUIRE(is_udp_egress(*event));
  kj::Own<DatagramChannel> channel = kj::heap<UdpEgressChannel>(kj::mv(socket));
  auto result = co_await static_cast<api::UdpEgressCustomEvent&>(*event).complete(kj::mv(channel));
  co_return rust::worker::CustomEventResult{.outcome = rust::worker::toRustOutcome(result.outcome)};
}

}  // namespace workerd::server
