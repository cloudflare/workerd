
// Copyright (c) 2025 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/io/worker-interface.capnp.h>
#include <workerd/util/completion-membrane.h>

#include <capnp/compat/byte-stream.h>
#include <kj/async-io.h>
#include <kj/mutex.h>

#include <atomic>

namespace workerd {

using kj::byte;

// Implements JsValue.ExternalPusher from worker-interface.capnp.
//
// ExternalPusher allows a remote peer to "push" certain kinds of objects into our address space
// so that they can then be embedded in `JsValue` as `External` values.
class ExternalPusherImpl: public rpc::JsValue::ExternalPusher::Server, public kj::Refcounted {
 public:
  ExternalPusherImpl(capnp::ByteStreamFactory& byteStreamFactory)
      : byteStreamFactory(byteStreamFactory) {}

  using ExternalPusher = rpc::JsValue::ExternalPusher;

  kj::Own<kj::AsyncInputStream> unwrapStream(ExternalPusher::InputStream::Client cap);

  // Box which holds the reason why an AbortSignal was aborted. May be either:
  // - A serialized V8 value if the signal was aborted from JavaScript.
  // - A KJ exception if the connection from the trigger was lost.
  // A pending abort reason received (or synthesized on disconnect) for an AbortSignal that
  // was deserialized from RPC. A null OneOf means no abort has arrived yet.
  using PendingAbortReason = kj::OneOf<kj::Array<byte>, kj::Exception>;

  // The box holding a PendingAbortReason. It is written at most once, from the receiving
  // IoContext's thread, but may be read — under the mutex — from any thread: an AbortSignal
  // that has crossed request boundaries polls it to answer getAborted()/getReason()
  // synchronously everywhere. While an awaitIo() delivery is armed on the receiving IoContext,
  // `deliveryPending` hides the box from synchronous polling until the callback runs
  // triggerAbort() or is destroyed on teardown.
  struct PendingAbortReasonBox: public kj::AtomicRefcounted {
    kj::MutexGuarded<PendingAbortReason> value;
    mutable std::atomic<bool> deliveryPending = false;

    // RAII handle held by an awaitIo() continuation while RPC abort delivery is in flight.
    // Safe to destroy on any thread if the receiving IoContext tears down without running the
    // continuation, so post-request polling immediately resumes seeing any remote abort.
    class DeliveryGuard final {
     public:
      explicit DeliveryGuard(kj::Arc<PendingAbortReasonBox> box): box(kj::mv(box)) {
        KJ_IF_SOME(b, this->box) {
          b->deliveryPending.store(true, std::memory_order_release);
        }
      }
      ~DeliveryGuard() noexcept {
        release();
      }
      DeliveryGuard(DeliveryGuard&& other) noexcept: box(kj::mv(other.box)) {
        other.box = kj::none;
      }
      DeliveryGuard& operator=(DeliveryGuard&& other) noexcept {
        if (this != &other) {
          release();
          box = kj::mv(other.box);
          other.box = kj::none;
        }
        return *this;
      }
      KJ_DISALLOW_COPY(DeliveryGuard);

      void release() noexcept {
        KJ_IF_SOME(b, box) {
          b->deliveryPending.store(false, std::memory_order_release);
          box = kj::none;
        }
      }

     private:
      kj::Maybe<kj::Arc<PendingAbortReasonBox>> box;
    };
  };

  struct AbortSignal {
    // Resolves when `reason` has been filled in.
    kj::Promise<void> signal;

    // The abort reason box, unfilled until `signal` resolves.
    kj::Arc<PendingAbortReasonBox> reason;
  };

  AbortSignal unwrapAbortSignal(ExternalPusher::AbortSignal::Client cap);

  kj::Promise<kj::Array<byte>> unwrapDelayedChannelToken(
      rpc::JsValue::ExternalPusher::DelayedChannelToken::Client cap);

  kj::Promise<void> pushByteStream(PushByteStreamContext context) override;
  kj::Promise<void> pushAbortSignal(PushAbortSignalContext context) override;
  kj::Promise<void> pushDelayedChannelToken(PushDelayedChannelTokenContext context) override;

 private:
  capnp::ByteStreamFactory& byteStreamFactory;

  capnp::CapabilityServerSet<ExternalPusher::InputStream> inputStreamSet;
  capnp::CapabilityServerSet<ExternalPusher::AbortSignal> abortSignalSet;
  capnp::CapabilityServerSet<ExternalPusher::DelayedChannelToken> delayedChannelTokenSet;

  kj::Promise<kj::Own<kj::AsyncInputStream>> unwrapStreamImpl(
      ExternalPusher::InputStream::Client cap);

  kj::Promise<void> unwrapAbortSignalImpl(
      ExternalPusher::AbortSignal::Client cap, kj::Arc<PendingAbortReasonBox> pendingReason);

  class InputStreamImpl;
  class AbortSignalImpl;
  class DelayedChannelTokenImpl;
};

// CallRedirector for JS RPC session membranes. Intercepts ExternalPusher.pushAbortSignal() so
// `trigger` crosses unwrapped (never keeping sessions open or getting revoked) and `signal` uses
// `detachResultWrapper()` (so it still unwraps on round-trip for `abortSignalSet.getLocalServer()`
// without holding a reference to the session membrane).
kj::Maybe<capnp::Capability::Client> redirectPushAbortSignal(uint64_t interfaceId,
    uint16_t methodId,
    capnp::Capability::Client target,
    kj::FunctionParam<DetachedMembraneWrapper()> detachResultWrapper);

// Returns a capability to write into a `delayed*ChannelToken` External. Once `token` resolves, it
// is pushed to `pusher`, and the capability resolves to the result.
//
// The capability owns this work, so it continues for as long as the recipient holds the
// capability, even if the sending request ends first. If `token` fails, the capability breaks
// with that failure, which the recipient sees when it unwraps the token.
rpc::JsValue::ExternalPusher::DelayedChannelToken::Client sendDelayedChannelToken(
    rpc::JsValue::ExternalPusher::Client pusher, kj::Promise<kj::Array<byte>> token);

}  // namespace workerd
