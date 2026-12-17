// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Durable Object containers: what the Rust client (server/container/), which serves
// `rpc::Container`, needs of C++: `ByteStream`s made by the worker factory's
// `capnp::ByteStreamFactory`, and the channels a container's egress forwards to.

#include "worker-factory-impl.h"

#include <kj/compat/http.h>

namespace workerd::server {

namespace {

// A Rust stream the Worker writes, a process's stdin or a tunnel's upstream, whose
// `shutdownWrite()` ends it. Dropping it without `end()` aborts it.
class ShutdownOnEndStream final: public capnp::ExplicitEndOutputStream {
 public:
  explicit ShutdownOnEndStream(kj::Own<kj::AsyncIoStream> inner): inner(kj::mv(inner)) {}

  kj::Promise<void> write(kj::ArrayPtr<const byte> buffer) override {
    return inner->write(buffer);
  }
  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const byte>> pieces) override {
    return inner->write(pieces);
  }
  kj::Promise<void> whenWriteDisconnected() override {
    return inner->whenWriteDisconnected();
  }
  kj::Promise<void> end() override {
    inner->shutdownWrite();
    return kj::READY_NOW;
  }

 private:
  kj::Own<kj::AsyncIoStream> inner;
};

// The answer of a Worker's `connect()` to a container's TCP egress, whose CONNECT from the
// sidecar is already accepted: an acceptance has nothing more to say.
class TcpEgressConnectResponse final: public kj::HttpService::ConnectResponse {
 public:
  void accept(uint statusCode, kj::StringPtr statusText, const kj::HttpHeaders& headers) override {}

  kj::Own<kj::AsyncOutputStream> reject(uint statusCode,
      kj::StringPtr statusText,
      const kj::HttpHeaders& headers,
      kj::Maybe<uint64_t> expectedBodySize = kj::none) override {
    KJ_FAIL_REQUIRE("TCP egress worker rejected the connection: ", statusCode, " ", statusText);
  }
};

}  // namespace

kj::Rc<capnp::ClientHook> factory_byte_stream(
    const WorkerFactory& factory, kj::Own<kj::AsyncIoStream> writer) {
  return capnp::ClientHook::from(
      factory.getImpl().byteStreamFactory.kjToCapnp(kj::heap<ShutdownOnEndStream>(kj::mv(writer))));
}

kj::Own<ByteStreamOutput> factory_byte_stream_output(
    const WorkerFactory& factory, kj::Rc<capnp::ClientHook> stream) {
  return factory.getImpl().byteStreamFactory.capnpToKjExplicitEnd(
      capnp::ByteStream::Client(kj::mv(stream)));
}

kj::Promise<void> byte_stream_output_write(
    ByteStreamOutput& output, ::rust::Slice<const uint8_t> data) {
  return output.write(kj::ArrayPtr<const byte>(data.data(), data.size()));
}

kj::Promise<void> byte_stream_output_end(kj::Own<ByteStreamOutput> output) {
  co_await output->end();
}

void byte_stream_output_abort(ByteStreamOutput& output, kj::Exception reason) {
  output.abortWrite(kj::mv(reason));
}

kj::Own<EgressChannel> factory_decode_egress_token(
    const WorkerFactory& factory, ::rust::Slice<const uint8_t> token) {
  auto channel = factory.getImpl().channelTokenHandler.decodeSubrequestChannelToken(
      IoChannelFactory::ChannelTokenUsage::RPC,
      kj::ArrayPtr<const byte>(token.data(), token.size()));
  return kj::heap<EgressChannel>(kj::mv(channel));
}

kj::Own<WorkerInterface> egress_channel_start_request(const EgressChannel& channel) {
  return channel.channel->startRequest({});
}

kj::Promise<void> egress_channel_connect(const WorkerFactory& factory,
    const EgressChannel& channel,
    ::rust::Str host,
    kj::Own<kj::AsyncIoStream> tunnel) {
  auto worker = channel.channel->startRequest({});
  auto destAddr = kj::str(host);
  TcpEgressConnectResponse response;
  kj::HttpHeaders headers(*factory.getImpl().headerTable);
  co_await worker->connect(destAddr, headers, *tunnel, response, {});
}

}  // namespace workerd::server
