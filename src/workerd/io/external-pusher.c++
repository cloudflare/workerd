// Copyright (c) 2025 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include <workerd/io/external-pusher.h>
#include <workerd/jsg/jsg.h>

#include <capnp/message.h>

namespace workerd {

// =======================================================================================
// ReadableStream handling

namespace {

// HACK: We need as async pipe, like kj::newOneWayPipe(), except supporting explicit end(). So we
//   wrap the two ends of the pipe in special adapters that track whether end() was called.
class ExplicitEndOutputPipeAdapter final: public capnp::ExplicitEndOutputStream {
 public:
  ExplicitEndOutputPipeAdapter(kj::Own<kj::AsyncOutputStream> inner, kj::Rc<bool> ended)
      : inner(kj::mv(inner)),
        ended(kj::mv(ended)) {}

  kj::Promise<void> write(kj::ArrayPtr<const byte> buffer) override {
    return KJ_REQUIRE_NONNULL(inner)->write(buffer);
  }
  kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const byte>> pieces) override {
    return KJ_REQUIRE_NONNULL(inner)->write(pieces);
  }

  bool tryWriteSync(kj::ArrayPtr<const byte> buffer) override {
    KJ_IF_SOME(i, inner) {
      return i->tryWriteSync(buffer);
    }
    // end() has already been called; let the async path surface the failure.
    return false;
  }
  bool tryWriteSync(kj::ArrayPtr<const kj::ArrayPtr<const byte>> pieces) override {
    KJ_IF_SOME(i, inner) {
      return i->tryWriteSync(pieces);
    }
    // end() has already been called; let the async path surface the failure.
    return false;
  }

  kj::Maybe<kj::Promise<uint64_t>> tryPumpFrom(
      kj::AsyncInputStream& input, uint64_t amount) override {
    return KJ_REQUIRE_NONNULL(inner)->tryPumpFrom(input, amount);
  }

  kj::Promise<void> whenWriteDisconnected() override {
    return KJ_REQUIRE_NONNULL(inner)->whenWriteDisconnected();
  }

  kj::Promise<void> end() override {
    // Signal to the other side that end() was actually called.
    *ended = true;
    inner = kj::none;
    return kj::READY_NOW;
  }

 private:
  kj::Maybe<kj::Own<kj::AsyncOutputStream>> inner;
  kj::Rc<bool> ended;
};

class ExplicitEndInputPipeAdapter final: public kj::AsyncInputStream {
 public:
  ExplicitEndInputPipeAdapter(
      kj::Own<kj::AsyncInputStream> inner, kj::Rc<bool> ended, kj::Maybe<uint64_t> expectedLength)
      : inner(kj::mv(inner)),
        ended(kj::mv(ended)),
        expectedLength(expectedLength) {}

  kj::Promise<size_t> tryRead(void* buffer, size_t minBytes, size_t maxBytes) override {
    size_t result = co_await inner->tryRead(buffer, minBytes, maxBytes);
    accountForRead(result, minBytes);
    co_return result;
  }

  kj::Maybe<size_t> tryReadSync(kj::ArrayPtr<kj::byte> buffer, size_t minBytes) override {
    KJ_IF_SOME(result, inner->tryReadSync(buffer, minBytes)) {
      accountForRead(result, minBytes);
      return result;
    }
    return kj::none;
  }

  kj::Maybe<uint64_t> tryGetLength() override {
    return inner->tryGetLength();
  }

  kj::Promise<uint64_t> pumpTo(kj::AsyncOutputStream& output, uint64_t amount) override {
    uint64_t result = co_await inner->pumpTo(output, amount);
    accountForRead(result, amount);
    co_return result;
  }

 private:
  kj::Own<kj::AsyncInputStream> inner;
  kj::Rc<bool> ended;
  kj::Maybe<uint64_t> expectedLength;

  // Records that `amount` bytes were consumed by an operation that returns fewer than `minBytes`
  // only at EOF. Every way of consuming the stream must report here, since callers may mix them,
  // e.g. pumping the advertised length and then reading to confirm EOF.
  void accountForRead(uint64_t amount, uint64_t minBytes) {
    KJ_IF_SOME(l, expectedLength) {
      KJ_ASSERT(amount <= l);
      l -= amount;
      if (l == 0) {
        // If we got all the bytes we expected, we treat this as a successful end, because the
        // underlying KJ pipe is not actually going to wait for the other side to drop. This is
        // consistent with the behavior of Content-Length in HTTP anyway.
        *ended = true;
      }
    }

    if (amount < minBytes && !*ended) {
      // EOF without end() means the writer went away mid-stream.
      JSG_FAIL_REQUIRE(Error, "ReadableStream received over RPC disconnected prematurely.");
    }
  }
};

}  // namespace

class ExternalPusherImpl::InputStreamImpl final: public ExternalPusher::InputStream::Server {
 public:
  InputStreamImpl(kj::Own<kj::AsyncInputStream> stream): stream(kj::mv(stream)) {}

  kj::Maybe<kj::Own<kj::AsyncInputStream>> stream;
};

kj::Promise<void> ExternalPusherImpl::pushByteStream(PushByteStreamContext context) {
  kj::Maybe<uint64_t> expectedLength;
  auto lp1 = context.getParams().getLengthPlusOne();
  if (lp1 > 0) {
    expectedLength = lp1 - 1;
  }

  auto pipe = kj::newOneWayPipe(expectedLength);

  auto endedFlag = kj::rc<bool>(false);

  auto out = kj::heap<ExplicitEndOutputPipeAdapter>(kj::mv(pipe.out), endedFlag.addRef());
  auto in =
      kj::heap<ExplicitEndInputPipeAdapter>(kj::mv(pipe.in), kj::mv(endedFlag), expectedLength);

  auto results = context.initResults(capnp::MessageSize{4, 2});

  results.setSource(inputStreamSet.add(kj::heap<InputStreamImpl>(kj::mv(in))));
  results.setSink(byteStreamFactory.kjToCapnp(kj::mv(out)));
  return kj::READY_NOW;
}

kj::Own<kj::AsyncInputStream> ExternalPusherImpl::unwrapStream(
    ExternalPusher::InputStream::Client cap) {
  return kj::newPromisedStream(unwrapStreamImpl(kj::mv(cap)));
}

kj::Promise<kj::Own<kj::AsyncInputStream>> ExternalPusherImpl::unwrapStreamImpl(
    ExternalPusher::InputStream::Client cap) {
  auto& unwrapped = KJ_REQUIRE_NONNULL(co_await inputStreamSet.getLocalServer(cap),
      "pushed external is not a byte stream", cap.debugInfo());

  co_return KJ_REQUIRE_NONNULL(kj::mv(kj::downcast<InputStreamImpl>(unwrapped).stream),
      "pushed byte stream has already been consumed");
}
// =======================================================================================
// AbortSignal handling

namespace {

// The jsrpc handler that receives aborts from the remote and triggers them locally
class AbortTriggerRpcServer final: public rpc::AbortTrigger::Server {
 public:
  AbortTriggerRpcServer(kj::Own<kj::PromiseFulfiller<void>> fulfiller,
      kj::Arc<ExternalPusherImpl::PendingAbortReasonBox> pendingReason)
      : fulfiller(kj::mv(fulfiller)),
        pendingReason(kj::mv(pendingReason)) {}

  kj::Promise<void> abort(AbortContext abortCtx) override {
    auto params = abortCtx.getParams();
    auto reason = params.getReason().getV8Serialized();

    *pendingReason->value.lockExclusive() = kj::heapArray(reason.asBytes());
    fulfiller->fulfill();
    return kj::READY_NOW;
  }

  ~AbortTriggerRpcServer() noexcept(false) {
    // Losing the capability means the signal will never be triggered, so this leaves the pending
    // reason empty and only unblocks an AbortSignal that is waiting.
    fulfiller->fulfill();
  }

 private:
  kj::Own<kj::PromiseFulfiller<void>> fulfiller;
  kj::Arc<ExternalPusherImpl::PendingAbortReasonBox> pendingReason;
};

}  // namespace

class ExternalPusherImpl::AbortSignalImpl final: public ExternalPusher::AbortSignal::Server {
 public:
  AbortSignalImpl(kj::Own<kj::PromiseFulfiller<rpc::AbortTrigger::Client>> triggerFulfiller)
      : triggerFulfiller(kj::mv(triggerFulfiller)) {}

  kj::Maybe<kj::Own<kj::PromiseFulfiller<rpc::AbortTrigger::Client>>> triggerFulfiller;
};

kj::Promise<void> ExternalPusherImpl::pushAbortSignal(PushAbortSignalContext context) {
  // We can't allocate the `AbortTriggerRpcServer` yet because we don't have the
  // `PendingAbortReason` box, because that MUST be allocated inside unwrapAbortSignal() so it
  // can be returned synchronously. So, we'll return a promise for a future `AbortTrigger`, and
  // we'll put the fulfiller into the `AbortSignalImpl` where `unwrapAbortSignalImpl()` can find
  // and fulfill it.
  auto triggerPaf = kj::newPromiseAndFulfiller<rpc::AbortTrigger::Client>();

  auto results = context.initResults(capnp::MessageSize{4, 2});
  results.setTrigger(kj::mv(triggerPaf.promise));
  results.setSignal(abortSignalSet.add(kj::heap<AbortSignalImpl>(kj::mv(triggerPaf.fulfiller))));

  return kj::READY_NOW;
}

ExternalPusherImpl::AbortSignal ExternalPusherImpl::unwrapAbortSignal(
    ExternalPusher::AbortSignal::Client cap) {
  // We need to return a result synchronously, including the PendingAbortReason box. But,
  // pushAbortSignal() might not have been received yet. So, we have to allocate the box here, so
  // we can return it. Then we can try to wire it up to the right trigger later, in
  // unwrapAbortSignalImpl().
  auto pendingReason = kj::arc<PendingAbortReasonBox>();
  auto promise = unwrapAbortSignalImpl(kj::mv(cap), pendingReason.addRef());

  return {
    .signal = kj::mv(promise),
    .reason = kj::mv(pendingReason),
  };
}

kj::Promise<void> ExternalPusherImpl::unwrapAbortSignalImpl(
    ExternalPusher::AbortSignal::Client cap, kj::Arc<PendingAbortReasonBox> pendingReason) {
  auto paf = kj::newPromiseAndFulfiller<void>();

  {
    auto& unwrapped = KJ_REQUIRE_NONNULL(
        co_await abortSignalSet.getLocalServer(cap), "pushed external is not an AbortSignal");

    auto triggerFulfiller =
        KJ_REQUIRE_NONNULL(kj::mv(kj::downcast<AbortSignalImpl>(unwrapped).triggerFulfiller),
            "pushed AbortSignal has already been consumed");

    triggerFulfiller->fulfill(
        kj::heap<AbortTriggerRpcServer>(kj::mv(paf.fulfiller), kj::mv(pendingReason)));

    // We don't need `cap` anymore.
    auto drop = kj::mv(cap);
  }

  co_await paf.promise;
}

namespace {

using PushAbortSignalResults = rpc::JsValue::ExternalPusher::PushAbortSignalResults;

// The target of a pushAbortSignal() call that a membrane redirected. It sends the call on to
// `target`, on the far side of the membrane, and passes its results back the way
// redirectPushAbortSignal() describes. Cap'n Proto doesn't wrap the results of a redirected call,
// so this wraps `signal` itself and leaves `trigger` as it is.
//
// It is a ClientHook rather than a Server so that the call goes on synchronously, as an ordinary
// call through the membrane would. A Server would start the call a turn later, behind the JS RPC
// call() whose arguments carry the signal. It couldn't tell send() from sendForPipeline() either,
// so it would wait for the results, adding a Return and a Release on every membrane, and would
// hand `signal` across still unresolved.
class PushAbortSignalRedirect final: public capnp::ClientHook, public kj::Refcounted {
 public:
  PushAbortSignalRedirect(capnp::Capability::Client target, DetachedMembraneWrapper signalWrapper)
      : target(capnp::ClientHook::from(kj::mv(target))),
        signalWrapper(kj::mv(signalWrapper)) {}

  capnp::Request<capnp::AnyPointer, capnp::AnyPointer> newCall(uint64_t interfaceId,
      uint16_t methodId,
      kj::Maybe<capnp::MessageSize> sizeHint,
      CallHints hints) override;

  VoidPromiseAndPipeline call(uint64_t interfaceId,
      uint16_t methodId,
      kj::Own<capnp::CallContextHook>&& context,
      CallHints hints) override {
    // A call that arrived over RPC. Copy its params into a new call, as RpcClient::call() does,
    // and let the context take the results from it.
    auto params = context->getParams();
    auto request = newCall(interfaceId, methodId, params.targetSize(), hints);
    request.set(params);
    context->releaseParams();
    return context->directTailCall(capnp::RequestHook::from(kj::mv(request)));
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
  class RedirectedRequest;

  kj::Own<capnp::ClientHook> target;
  DetachedMembraneWrapper signalWrapper;

  // The results the caller sees, as a pipeline.
  capnp::AnyPointer::Pipeline toPipeline(
      rpc::JsValue::ExternalPusher::AbortSignal::Client signal, rpc::AbortTrigger::Client trigger) {
    capnp::PipelineBuilder<PushAbortSignalResults> pipeline;
    pipeline.setSignal(kj::mv(signal));
    pipeline.setTrigger(kj::mv(trigger));
    return capnp::AnyPointer::Pipeline(capnp::PipelineHook::from(pipeline.build()));
  }
};

// A pushAbortSignal() call sent through a PushAbortSignalRedirect. It sends the call to the
// target the same way the caller sent it, with send() or sendForPipeline().
class PushAbortSignalRedirect::RedirectedRequest final: public capnp::RequestHook {
 public:
  RedirectedRequest(capnp::Request<capnp::AnyPointer, capnp::AnyPointer> request,
      kj::Own<PushAbortSignalRedirect> redirect)
      : request(kj::mv(request)),
        redirect(kj::mv(redirect)) {}

  capnp::RemotePromise<capnp::AnyPointer> send() override {
    auto sent = request.send();
    PushAbortSignalResults::Pipeline results(
        kj::mv(static_cast<capnp::AnyPointer::Pipeline&>(sent)));
    kj::Promise<capnp::Response<capnp::AnyPointer>> response = kj::mv(sent);

    // The response carries the same wrapped signal as the pipeline, so a caller that pipelines on
    // the call and one that waits for it hold the same capability.
    auto signal = redirect->signalWrapper.wrap(results.getSignal());
    auto pipeline = redirect->toPipeline(signal, results.getTrigger());
    auto wrapped = response.then(
        [signal = kj::mv(signal)](capnp::Response<capnp::AnyPointer>&& inner) mutable {
      auto owner = kj::heap<Results>();
      auto root = owner->message.getRoot<capnp::AnyPointer>();
      auto builder = root.initAs<PushAbortSignalResults>();
      builder.setSignal(kj::mv(signal));
      builder.setTrigger(inner.getAs<PushAbortSignalResults>().getTrigger());
      return capnp::Response<capnp::AnyPointer>(root.asReader(), kj::mv(owner));
    });
    return capnp::RemotePromise<capnp::AnyPointer>(kj::mv(wrapped), kj::mv(pipeline));
  }

  kj::Promise<void> sendStreaming() override {
    KJ_FAIL_REQUIRE("ExternalPusher.pushAbortSignal() is not a streaming method");
  }

  capnp::AnyPointer::Pipeline sendForPipeline() override {
    PushAbortSignalResults::Pipeline results(request.sendForPipeline());
    return redirect->toPipeline(
        redirect->signalWrapper.wrap(results.getSignal()), results.getTrigger());
  }

 private:
  // Owns the message that holds the results of a call sent with send().
  struct Results final: public capnp::ResponseHook {
    // The results, a struct with two capability pointers, fit in a small first segment.
    capnp::MallocMessageBuilder message{8};
  };

  capnp::Request<capnp::AnyPointer, capnp::AnyPointer> request;
  kj::Own<PushAbortSignalRedirect> redirect;
};

capnp::Request<capnp::AnyPointer, capnp::AnyPointer> PushAbortSignalRedirect::newCall(
    uint64_t interfaceId,
    uint16_t methodId,
    kj::Maybe<capnp::MessageSize> sizeHint,
    CallHints hints) {
  auto inner = target->newCall(interfaceId, methodId, sizeHint, hints);
  capnp::AnyPointer::Builder params = inner;
  return capnp::Request<capnp::AnyPointer, capnp::AnyPointer>(
      params, kj::heap<RedirectedRequest>(kj::mv(inner), kj::addRef(*this)));
}

}  // namespace

kj::Maybe<capnp::Capability::Client> redirectPushAbortSignal(uint64_t interfaceId,
    uint16_t methodId,
    capnp::Capability::Client target,
    kj::FunctionParam<DetachedMembraneWrapper()> detachResultWrapper) {
  static const uint16_t PUSH_ABORT_SIGNAL_METHOD_ID =
      capnp::Schema::from<rpc::JsValue::ExternalPusher>()
          .getMethodByName("pushAbortSignal")
          .getOrdinal();

  if (interfaceId != capnp::typeId<rpc::JsValue::ExternalPusher>() ||
      methodId != PUSH_ABORT_SIGNAL_METHOD_ID) {
    return kj::none;
  }
  return capnp::Capability::Client(
      kj::refcounted<PushAbortSignalRedirect>(kj::mv(target), detachResultWrapper()));
}

// =======================================================================================
// DelayedChannelToken handling

class ExternalPusherImpl::DelayedChannelTokenImpl final
    : public ExternalPusher::DelayedChannelToken::Server {
 public:
  DelayedChannelTokenImpl(kj::Array<byte> token): token(kj::mv(token)) {}

  kj::Promise<void> getToken(GetTokenContext context) override {
    context.getResults(capnp::MessageSize{4 + token.size() / sizeof(capnp::word), 0})
        .setToken(token);
    return kj::READY_NOW;
  }

  kj::Array<byte> token;
};

kj::Promise<void> ExternalPusherImpl::pushDelayedChannelToken(
    PushDelayedChannelTokenContext context) {
  auto token = kj::heapArray(context.getParams().getToken());
  auto cap = delayedChannelTokenSet.add(kj::heap<DelayedChannelTokenImpl>(kj::mv(token)));
  context.getResults(capnp::MessageSize{2, 1}).setCap(kj::mv(cap));
  return kj::READY_NOW;
}

kj::Promise<kj::Array<byte>> ExternalPusherImpl::unwrapDelayedChannelToken(
    rpc::JsValue::ExternalPusher::DelayedChannelToken::Client cap) {
  KJ_IF_SOME(unwrapped, co_await delayedChannelTokenSet.getLocalServer(cap)) {
    // Copy rather than move, since getToken() may still be asked for the token.
    co_return kj::heapArray(kj::downcast<DelayedChannelTokenImpl>(unwrapped).token.asPtr());
  }

  // The capability settled on something other than one of our own DelayedChannelTokenImpls: it
  // was pushed to a different ExternalPusher, or reached us through a proxy or membrane that
  // did not unwrap. Ask it for the token instead.
  auto response = co_await cap.getTokenRequest(capnp::MessageSize{4, 0}).send();
  co_return kj::heapArray(response.getToken());
}

rpc::JsValue::ExternalPusher::DelayedChannelToken::Client sendDelayedChannelToken(
    rpc::JsValue::ExternalPusher::Client pusher, kj::Promise<kj::Array<byte>> token) {
  return token.then([pusher = kj::mv(pusher)](kj::Array<byte> token) mutable {
    auto req = pusher.pushDelayedChannelTokenRequest(
        capnp::MessageSize{4 + token.size() / sizeof(capnp::word), 0});
    req.setToken(token);
    return req.send().getCap();
  });
}

}  // namespace workerd
