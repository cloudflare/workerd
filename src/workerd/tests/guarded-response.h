// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <capnp/capability.h>

namespace workerd::test {

struct GuardedResponseState final: public kj::Refcounted {
  bool created = false;
  bool destroyed = false;
};

// A ResponseHook that owns a heap KJ async object so finalizing a stranded capnp::Response inside
// V8 garbage collection trips DISALLOW_KJ_IO_DESTRUCTORS_SCOPE (modeling an event-loop-bound
// RpcResponseImpl / QuestionRef).
class AsyncGuardedResponseHook final: public capnp::ResponseHook {
 public:
  AsyncGuardedResponseHook(kj::Own<capnp::ResponseHook> inner, kj::Rc<GuardedResponseState> state)
      : inner(kj::mv(inner)),
        state(kj::mv(state)) {
    this->state->created = true;
  }
  ~AsyncGuardedResponseHook() noexcept(false) override {
    state->destroyed = true;
  }

 private:
  kj::Own<capnp::ResponseHook> inner;
  kj::Rc<GuardedResponseState> state;
  kj::PromiseFulfillerPair<void> asyncGuard = kj::newPromiseAndFulfiller<void>();
};

class AsyncGuardedRequestHook final: public capnp::RequestHook {
 public:
  AsyncGuardedRequestHook(kj::Own<capnp::RequestHook> inner, kj::Rc<GuardedResponseState> state)
      : inner(kj::mv(inner)),
        state(kj::mv(state)) {}

  capnp::RemotePromise<capnp::AnyPointer> send() override {
    auto parts = inner->send().releaseParts();
    auto wrapped = parts.promise.then(
        [state = state.addRef()](capnp::Response<capnp::AnyPointer>&& response) mutable {
      capnp::AnyPointer::Reader reader = response;
      return capnp::Response<capnp::AnyPointer>(reader,
          kj::heap<AsyncGuardedResponseHook>(
              capnp::ResponseHook::from(kj::mv(response)), kj::mv(state)));
    });
    return capnp::RemotePromise<capnp::AnyPointer>(kj::mv(wrapped), kj::mv(parts.pipeline));
  }

  kj::Promise<void> sendStreaming() override {
    return inner->sendStreaming();
  }

  capnp::AnyPointer::Pipeline sendForPipeline() override {
    return inner->sendForPipeline();
  }

 private:
  kj::Own<capnp::RequestHook> inner;
  kj::Rc<GuardedResponseState> state;
};

class AsyncGuardedClientHook final: public capnp::ClientHook {
 public:
  AsyncGuardedClientHook(kj::Rc<capnp::ClientHook> inner, kj::Rc<GuardedResponseState> state)
      : inner(kj::mv(inner)),
        state(kj::mv(state)) {}

  capnp::Request<capnp::AnyPointer, capnp::AnyPointer> newCall(uint64_t interfaceId,
      uint16_t methodId,
      kj::Maybe<capnp::MessageSize> sizeHint,
      CallHints hints) override {
    auto req = inner->newCall(interfaceId, methodId, sizeHint, hints);
    capnp::AnyPointer::Builder builder = req;
    return capnp::Request<capnp::AnyPointer, capnp::AnyPointer>(builder,
        kj::heap<AsyncGuardedRequestHook>(capnp::RequestHook::from(kj::mv(req)), state.addRef()));
  }

  VoidPromiseAndPipeline call(uint64_t interfaceId,
      uint16_t methodId,
      kj::Rc<capnp::CallContextHook> context,
      CallHints hints) override {
    auto req = newCall(interfaceId, methodId, kj::none, hints);
    req.set(context->getParams());
    context->releaseParams();
    return {context->tailCall(capnp::RequestHook::from(kj::mv(req))), kj::none};
  }

  kj::Maybe<capnp::ClientHook&> getResolved() override {
    return kj::none;
  }

  kj::Maybe<kj::Promise<kj::Rc<capnp::ClientHook>>> whenMoreResolved() override {
    return kj::none;
  }

  kj::Maybe<int> getFd() override {
    return kj::none;
  }

 private:
  kj::Rc<capnp::ClientHook> inner;
  kj::Rc<GuardedResponseState> state;
};

template <typename Cap>
Cap::Client wrapWithAsyncGuardedResponses(
    typename Cap::Client client, kj::Rc<GuardedResponseState> state) {
  return capnp::Capability::Client(
      kj::rc<AsyncGuardedClientHook>(capnp::ClientHook::from(kj::mv(client)), kj::mv(state)))
      .castAs<Cap>();
}

}  // namespace workerd::test
