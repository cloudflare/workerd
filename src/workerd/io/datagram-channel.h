// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <kj/array.h>
#include <kj/async.h>

namespace workerd {

inline constexpr uint64_t UDP_PROXY_STATUS_DETAIL_ID = 0xbda10930a0acb3b6;

class DatagramChannel {
 public:
  virtual ~DatagramChannel() noexcept(false) = default;
  // Ends the channel, cancelling pending operations and releasing per-flow state (such as
  // unregistering an inbound flow from its listener so subsequent datagrams start a new flow).
  virtual void close() {}

  // Ends sending after prior pipelined sends complete locally, reporting transport errors.
  // Receiving remains available until the owning channel is closed.
  virtual kj::Promise<void> end() {
    return kj::READY_NOW;
  }

  virtual uint32_t getMaxDatagramSize() const {
    return 65507;
  }

  // One datagram, or none for flow EOF. Only one receive may be pending at a time.
  virtual kj::Promise<kj::Maybe<kj::Array<kj::byte>>> receive() = 0;
  // One send is exactly one packet, including an empty array. Caller keeps bytes alive
  // until completion. Success is local acceptance, never acknowledgement by the peer.
  virtual kj::Promise<void> send(kj::ArrayPtr<const kj::byte> datagram) = 0;
};

}  // namespace workerd
