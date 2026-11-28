// Copyright (c) 2017-2023 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "worker-rpc-pipelined-call.h"

#include <kj/debug.h>

namespace workerd::api {

JsRpcPipelinedCall::JsRpcPipelinedCall(Target target,
    kj::Array<kj::String> methodPath,
    JsRpcOperation operation,
    kj::Maybe<tracing::SpanContext> callerSpanContext)
    : targetReturnedPipeline(target.returnedPipeline.fork()),
      targetSentOn(kj::mv(target.sentOn)),
      targetCall(kj::mv(target.pipelinedCall)),
      methodPath(kj::mv(methodPath)),
      operation(operation),
      callerSpanContext(kj::mv(callerSpanContext)) {}

kj::Promise<JsRpcPipelinedCall::Response> JsRpcPipelinedCall::orFailAsOnEmptyObject(
    kj::Rc<JsRpcPipelinedCall> call, kj::Promise<Response> sent) {
  kj::Maybe<kj::Exception> failure;
  try {
    co_return co_await sent;
  } catch (...) {
    failure = kj::getCaughtExceptionAsKj();
  }

  auto& exception = KJ_ASSERT_NONNULL(failure);
  if (exception.getType() == kj::Exception::Type::FAILED) {
    KJ_IF_SOME(found, co_await call->findCallOnResultWithoutPipeline()) {
      co_return co_await found.sendForEmptyObject();
    }
  }
  // A call on a missing pipeline fails as FAILED. Anything else is not that, and need not wait
  // to learn how the calls before this one ended.
  kj::throwException(kj::mv(exception));
}

kj::Promise<void> JsRpcPipelinedCall::unlessCallFailsOnEmptyObject(
    kj::Rc<JsRpcPipelinedCall> call, kj::Promise<void> pushed) {
  kj::Maybe<kj::Exception> failure;
  try {
    co_await pushed;
    co_return;
  } catch (...) {
    failure = kj::getCaughtExceptionAsKj();
  }

  auto& exception = KJ_ASSERT_NONNULL(failure);
  if (exception.getType() == kj::Exception::Type::FAILED &&
      co_await call->findCallOnResultWithoutPipeline() != kj::none) {
    co_await kj::Promise<void>(kj::NEVER_DONE);
  }
  kj::throwException(kj::mv(exception));
}

kj::Promise<kj::Maybe<JsRpcPipelinedCall&>> JsRpcPipelinedCall::findCallOnResultWithoutPipeline() {
  kj::Maybe<JsRpcPipelinedCall&> next = *this;
  while (next != kj::none) {
    auto& candidate = KJ_ASSERT_NONNULL(next);
    // The promise is abandoned only if the IoContext is being torn down.
    auto returnedPipeline = co_await candidate.targetReturnedPipeline.addBranch().catch_(
        [](kj::Exception&&) { return true; });
    if (!returnedPipeline) {
      co_return candidate;
    }
    next = candidate.targetCall.map(
        [](kj::Rc<JsRpcPipelinedCall>& value) -> JsRpcPipelinedCall& { return *value; });
  }
  co_return kj::none;
}

kj::Promise<JsRpcPipelinedCall::Response> JsRpcPipelinedCall::sendForEmptyObject() {
  auto request = targetSentOn.callRequest();
  auto path = request.initMethodPath(methodPath.size());
  for (auto i: kj::indices(methodPath)) {
    path.set(i, methodPath[i]);
  }
  if (operation == JsRpcOperation::GET_PROPERTY) {
    request.getOperation().setGetProperty();
  }
  KJ_IF_SOME(context, callerSpanContext) {
    context.toCapnp(request.initCallerSpanContext());
  }
  request.setOnResultWithoutPipeline(true);
  return request.send().then([](Response&& response) { return kj::mv(response); });
}

}  // namespace workerd::api
