// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <capnp/capability.h>

namespace workerd {

// Forwards every call to another capability and never reports itself as a promise, whether or
// not that capability is one.
//
// Sending a promise capability over an RPC connection costs two messages beyond what a settled
// one costs: a `Resolve` when the promise settles, and the `Release` of the promise once the
// receiver has switched to what it resolved to. The `Resolve` lets the receiver wait for the
// promise and send later calls by a shorter path. A receiver that does neither can be sent this
// wrapper instead.
//
// Calls made before the wrapped promise settles wait for it, in order, as they would have. If the
// promise is rejected, every call fails with its exception, but nothing tells the receiver that
// the capability is broken before it calls.
class SettledCapabilityHook final: public capnp::ClientHook, public kj::Refcounted {
 public:
  explicit SettledCapabilityHook(kj::Own<capnp::ClientHook> inner): inner(kj::mv(inner)) {}

  capnp::Request<capnp::AnyPointer, capnp::AnyPointer> newCall(uint64_t interfaceId,
      uint16_t methodId,
      kj::Maybe<capnp::MessageSize> sizeHint,
      CallHints hints) override {
    return inner->newCall(interfaceId, methodId, sizeHint, hints);
  }

  VoidPromiseAndPipeline call(uint64_t interfaceId,
      uint16_t methodId,
      kj::Own<capnp::CallContextHook>&& context,
      CallHints hints) override {
    return inner->call(interfaceId, methodId, kj::mv(context), hints);
  }

  kj::Maybe<capnp::ClientHook&> getResolved() override {
    return kj::none;
  }

  kj::Maybe<kj::Promise<kj::Own<capnp::ClientHook>>> whenMoreResolved() override {
    return kj::none;
  }

  kj::Own<capnp::ClientHook> addRef() override {
    return kj::addRef(*this);
  }

  kj::Maybe<int> getFd() override {
    return kj::none;
  }

 private:
  kj::Own<capnp::ClientHook> inner;
};

// Wraps `cap` in a SettledCapabilityHook.
template <typename Client>
Client settledCapability(Client cap) {
  return Client(kj::refcounted<SettledCapabilityHook>(capnp::ClientHook::from(kj::mv(cap))));
}

}  // namespace workerd
