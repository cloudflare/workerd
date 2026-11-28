// Copyright (c) 2017-2023 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "worker-rpc-pipelined-call.h"

#include <kj/test.h>

namespace workerd::api {
namespace {

constexpr kj::StringPtr EMPTY_OBJECT_ERROR = "failed as on an empty object"_kj;

// A call that a RecordingTarget received.
struct ReceivedCall {
  kj::String methodPath;
  bool isGetProperty;
  bool onResultWithoutPipeline;
  kj::Maybe<tracing::SpanContext> callerSpanContext;
};

// Records the calls that it receives. It fails those marked `onResultWithoutPipeline`, as a
// callee does, and returns from the others.
class RecordingTarget final: public rpc::JsRpcTarget::Server {
 public:
  explicit RecordingTarget(kj::Vector<ReceivedCall>& calls): calls(calls) {}

  kj::Promise<void> call(CallContext context) override {
    auto params = context.getParams();
    KJ_REQUIRE(params.isMethodPath());
    calls.add(ReceivedCall{
      .methodPath = kj::strArray(params.getMethodPath(), "."),
      .isGetProperty = params.getOperation().isGetProperty(),
      .onResultWithoutPipeline = params.getOnResultWithoutPipeline(),
      .callerSpanContext = params.hasCallerSpanContext()
          ? kj::Maybe(tracing::SpanContext::fromCapnp(params.getCallerSpanContext()))
          : kj::none,
    });
    if (params.getOnResultWithoutPipeline()) {
      return KJ_EXCEPTION(FAILED, kj::str(EMPTY_OBJECT_ERROR));
    }
    return kj::READY_NOW;
  }

 private:
  kj::Vector<ReceivedCall>& calls;
};

struct TestContext {
  kj::EventLoop loop;
  kj::WaitScope waitScope{loop};
  kj::Vector<ReceivedCall> calls;
  rpc::JsRpcTarget::Client sentOn = kj::heap<RecordingTarget>(calls);

  // A call pipelined on a call that was sent on `sentOn` and returns as `returnedPipeline` says.
  kj::Rc<JsRpcPipelinedCall> pipelinedCall(kj::Promise<bool> returnedPipeline,
      kj::StringPtr method,
      JsRpcOperation operation = JsRpcOperation::CALL,
      kj::Maybe<kj::Rc<JsRpcPipelinedCall>> targetCall = kj::none,
      kj::Maybe<tracing::SpanContext> callerSpanContext = kj::none) {
    return kj::rc<JsRpcPipelinedCall>(
        JsRpcPipelinedCall::Target{
          .returnedPipeline = kj::mv(returnedPipeline),
          .sentOn = sentOn,
          .pipelinedCall = kj::mv(targetCall),
        },
        kj::arr(kj::str(method)), operation, kj::mv(callerSpanContext));
  }

  // The response of a call that succeeded.
  kj::Promise<JsRpcPipelinedCall::Response> succeeded() {
    kj::Vector<ReceivedCall> ignored;
    rpc::JsRpcTarget::Client target = kj::heap<RecordingTarget>(ignored);
    auto request = target.callRequest();
    request.initMethodPath(0);
    auto response = request.send().wait(waitScope);
    return kj::mv(response);
  }

  // The failure of a call that was delivered to a result with no pipeline.
  kj::Exception calledNullCapability() {
    return KJ_EXCEPTION(FAILED, "Called null capability.");
  }

  kj::Exception expectFailure(kj::Promise<JsRpcPipelinedCall::Response> promise) {
    return KJ_ASSERT_NONNULL(
        kj::runCatchingExceptions([&]() { promise.wait(waitScope); }), "call succeeded");
  }
};

KJ_TEST("a pipelined call that succeeds does not wait for the call it was made on") {
  TestContext test;
  auto call = test.pipelinedCall(kj::NEVER_DONE, "foo"_kj);

  JsRpcPipelinedCall::orFailAsOnEmptyObject(kj::mv(call), test.succeeded()).wait(test.waitScope);

  KJ_EXPECT(test.calls.size() == 0);
}

KJ_TEST("a pipelined call that fails other than as FAILED fails so without waiting") {
  TestContext test;
  auto call = test.pipelinedCall(kj::NEVER_DONE, "foo"_kj);

  auto exception = test.expectFailure(JsRpcPipelinedCall::orFailAsOnEmptyObject(
      kj::mv(call), KJ_EXCEPTION(DISCONNECTED, "connection lost")));

  KJ_EXPECT(exception.getType() == kj::Exception::Type::DISCONNECTED);
  KJ_EXPECT(exception.getDescription() == "connection lost");
  KJ_EXPECT(test.calls.size() == 0);
}

KJ_TEST("a pipelined call that fails on a result with a pipeline fails with its own error") {
  TestContext test;
  auto call = test.pipelinedCall(true, "foo"_kj);

  auto exception = test.expectFailure(JsRpcPipelinedCall::orFailAsOnEmptyObject(
      kj::mv(call), KJ_EXCEPTION(FAILED, "the callee's own error")));

  KJ_EXPECT(exception.getDescription() == "the callee's own error");
  KJ_EXPECT(test.calls.size() == 0);
}

KJ_TEST("a pipelined call that fails on a result with no pipeline is sent again to be failed") {
  TestContext test;
  auto returned = kj::newPromiseAndFulfiller<bool>();
  auto call = test.pipelinedCall(kj::mv(returned.promise), "foo"_kj, JsRpcOperation::GET_PROPERTY,
      kj::none, tracing::SpanContext(tracing::TraceId(1, 2), tracing::SpanId(3)));

  auto promise =
      JsRpcPipelinedCall::orFailAsOnEmptyObject(kj::mv(call), test.calledNullCapability());
  // Nothing is sent before the call that this one was made on has returned.
  KJ_EXPECT(!promise.poll(test.waitScope));
  KJ_EXPECT(test.calls.size() == 0);

  returned.fulfiller->fulfill(false);
  auto exception = test.expectFailure(kj::mv(promise));

  KJ_EXPECT(exception.getDescription().contains(EMPTY_OBJECT_ERROR), exception);
  KJ_ASSERT(test.calls.size() == 1);
  KJ_EXPECT(test.calls[0].methodPath == "foo");
  KJ_EXPECT(test.calls[0].isGetProperty);
  KJ_EXPECT(test.calls[0].onResultWithoutPipeline);
  auto& spanContext = KJ_ASSERT_NONNULL(test.calls[0].callerSpanContext);
  KJ_EXPECT(spanContext.getTraceId() == tracing::TraceId(1, 2));
  KJ_EXPECT(spanContext.getSpanId() == tracing::SpanId(3));
}

KJ_TEST("a call pipelined on a call that had no pipeline to be made on fails as that call does") {
  TestContext test;
  // `first` was made on a result with no pipeline, and so failed. `second` was made on the
  // result of `first`.
  auto first = test.pipelinedCall(false, "first"_kj);
  auto second = test.pipelinedCall(true, "second"_kj, JsRpcOperation::CALL, first.addRef());

  auto exception = test.expectFailure(
      JsRpcPipelinedCall::orFailAsOnEmptyObject(kj::mv(second), test.calledNullCapability()));

  KJ_EXPECT(exception.getDescription().contains(EMPTY_OBJECT_ERROR), exception);
  KJ_ASSERT(test.calls.size() == 1);
  KJ_EXPECT(test.calls[0].methodPath == "first");
  KJ_EXPECT(!test.calls[0].isGetProperty);
  KJ_EXPECT(test.calls[0].callerSpanContext == kj::none);
}

KJ_TEST("an argument pushed for a call on a result with no pipeline leaves the error to the call") {
  TestContext test;
  auto call = test.pipelinedCall(false, "foo"_kj);

  auto pushed = JsRpcPipelinedCall::unlessCallFailsOnEmptyObject(
      kj::mv(call), kj::Promise<void>(test.calledNullCapability()));

  KJ_EXPECT(!pushed.poll(test.waitScope));
  KJ_EXPECT(test.calls.size() == 0);
}

KJ_TEST("an argument pushed for a call on a result with a pipeline settles as the push does") {
  TestContext test;
  auto expectFailure = [&](kj::Promise<void> pushed) {
    return KJ_ASSERT_NONNULL(
        kj::runCatchingExceptions([&]() { pushed.wait(test.waitScope); }), "push succeeded");
  };

  JsRpcPipelinedCall::unlessCallFailsOnEmptyObject(
      test.pipelinedCall(kj::NEVER_DONE, "foo"_kj), kj::READY_NOW)
      .wait(test.waitScope);

  auto failed = expectFailure(
      JsRpcPipelinedCall::unlessCallFailsOnEmptyObject(test.pipelinedCall(true, "foo"_kj),
          kj::Promise<void>(KJ_EXCEPTION(FAILED, "the owner refused"))));
  KJ_EXPECT(failed.getDescription() == "the owner refused");

  auto disconnected = expectFailure(
      JsRpcPipelinedCall::unlessCallFailsOnEmptyObject(test.pipelinedCall(kj::NEVER_DONE, "foo"_kj),
          kj::Promise<void>(KJ_EXCEPTION(DISCONNECTED, "connection lost"))));
  KJ_EXPECT(disconnected.getType() == kj::Exception::Type::DISCONNECTED);
}

}  // namespace
}  // namespace workerd::api
