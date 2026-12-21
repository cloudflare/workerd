// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <kj/compat/http.h>

namespace workerd {

// Override individual operations in tests while retaining the behavior of the wrapped WebSocket.
class ForwardingWebSocket: public kj::WebSocket {
 public:
  explicit ForwardingWebSocket(kj::Own<kj::WebSocket> inner): inner(kj::mv(inner)) {}

  kj::Promise<void> whenAborted() override {
    return inner->whenAborted();
  }
  kj::Promise<void> send(kj::ArrayPtr<const kj::byte> message) override {
    return inner->send(message);
  }
  kj::Promise<void> send(kj::ArrayPtr<const char> message) override {
    return inner->send(message);
  }
  kj::Promise<void> close(uint16_t code, kj::StringPtr reason) override {
    return inner->close(code, reason);
  }
  kj::Promise<Message> receive(size_t maxSize) override {
    return inner->receive(maxSize);
  }
  void disconnect() override {
    inner->disconnect();
  }
  void abort() override {
    inner->abort();
  }
  uint64_t sentByteCount() override {
    return inner->sentByteCount();
  }
  uint64_t receivedByteCount() override {
    return inner->receivedByteCount();
  }
  kj::Maybe<kj::String> getPreferredExtensions(ExtensionsContext context) override {
    return inner->getPreferredExtensions(context);
  }

 private:
  kj::Own<kj::WebSocket> inner;
};

}  // namespace workerd
