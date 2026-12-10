// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

// The C++ half of the capnp-kj bridge: KJ's RPC system as capnp-rust's capability hooks see it.
// See ffi.rs. This header declares what cxx's bridge needs, the opaque types and the functions
// Rust calls, and what C++ code that hands capabilities to Rust uses, clientToRust() and
// clientFromRust(); the bridge's implementation is in ffi.c++.

#include <rust/cxx.h>

#include <capnp/any.h>
#include <capnp/capability.h>
#include <capnp/message.h>
#include <kj/async.h>
#include <kj/memory.h>

namespace workerd::rust::capnp_kj {

// Rust types, defined in the generated bridge header (which includes this file).
struct RustMessage;
struct RustServer;
struct SentCall;

// A standalone message with its own capability table, copied from part of another message. Rust
// reads its segments in place and takes a reference to each of its capabilities.
class CxxMessage {
 public:
  // Copies `root`, in one allocation that holds both the message and its first segment, sized to
  // fit the copy.
  static kj::Own<CxxMessage> copy(capnp::AnyPointer::Reader root);

  KJ_DISALLOW_COPY_AND_MOVE(CxxMessage);

  kj::ArrayPtr<const capnp::word> getSegment() const {
    return segment;
  }
  size_t getCapCount() const {
    return caps.getTable().size();
  }
  // Returns a new reference to capability `index`.
  kj::Maybe<kj::Own<capnp::ClientHook>> getCap(size_t index);

 private:
  class Disposer;

  // `segment` is zeroed, exactly the size of the copy, and outlives the message.
  CxxMessage(capnp::AnyPointer::Reader root, kj::ArrayPtr<capnp::word> segment);

  // A copy of a known size fits one segment exactly, as in capnp's copyToUnchecked(), which
  // FlatMessageBuilder exists for. Unlike MallocMessageBuilder given a first segment, it doesn't
  // zero the segment again when destroyed, just before the segment is freed.
  capnp::FlatMessageBuilder builder;
  mutable capnp::BuilderCapabilityTable caps;
  kj::ArrayPtr<const capnp::word> segment;
};

// A call sent from Rust: its response, copied for Rust to read.
struct CxxCall {
  kj::Promise<kj::Own<CxxMessage>> response;
};

// A pending resolution of a capability, from `ClientHook::whenMoreResolved()`.
struct CxxResolve {
  kj::Promise<kj::Own<capnp::ClientHook>> resolved;
};

kj::Own<capnp::ClientHook> client_add_ref(const capnp::ClientHook& hook);
size_t client_ptr(const capnp::ClientHook& hook);
kj::Maybe<kj::Own<capnp::ClientHook>> client_get_resolved(const capnp::ClientHook& hook);
kj::Maybe<kj::Own<CxxResolve>> client_when_more_resolved(const capnp::ClientHook& hook);
kj::Promise<kj::Own<capnp::ClientHook>> resolve_wait(kj::Own<CxxResolve> resolve);
kj::Promise<void> client_when_resolved(kj::Own<capnp::ClientHook> hook);
kj::Own<capnp::ClientHook> new_broken_cap(kj::Exception exception);

SentCall client_send(const capnp::ClientHook& hook,
    uint64_t interfaceId,
    uint16_t methodId,
    const RustMessage& params);
kj::Promise<void> client_send_streaming(kj::Own<capnp::ClientHook> hook,
    uint64_t interfaceId,
    uint16_t methodId,
    ::rust::Box<RustMessage> params);

kj::Promise<kj::Own<CxxMessage>> call_response(kj::Own<CxxCall> call);

kj::Own<capnp::PipelineHook> pipeline_add_ref(const capnp::PipelineHook& pipeline);
kj::Own<capnp::ClientHook> pipeline_get_cap(
    const capnp::PipelineHook& pipeline, ::rust::Slice<const uint16_t> pointerIndices);

::rust::Slice<const uint8_t> message_segment(const CxxMessage& message);
size_t message_cap_count(const CxxMessage& message);
kj::Maybe<kj::Own<capnp::ClientHook>> message_get_cap(CxxMessage& message, size_t index);

kj::Own<capnp::ClientHook> new_rust_server_client(::rust::Box<RustServer> server);
void context_set_results(capnp::CallContextHook& context, const RustMessage& results);

// Typed conveniences for C++ code that hands capabilities to Rust or takes them back.

template <typename Client>
kj::Own<capnp::ClientHook> clientToRust(Client client) {
  return capnp::ClientHook::from(kj::mv(client));
}

template <typename Interface>
Interface::Client clientFromRust(kj::Own<capnp::ClientHook> hook) {
  return typename Interface::Client(kj::mv(hook));
}

}  // namespace workerd::rust::capnp_kj
