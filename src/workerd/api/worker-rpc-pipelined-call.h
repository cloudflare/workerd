// Copyright (c) 2017-2023 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/io/trace.h>
#include <workerd/io/worker-interface.capnp.h>

#include <kj/async.h>
#include <kj/refcount.h>
#include <kj/string.h>

namespace workerd::api {

// What a JS RPC call does with the property that it names.
enum class JsRpcOperation {
  CALL,
  GET_PROPERTY,
};

// A JS RPC call made on the result of a call that had not returned yet, by promise pipelining.
//
// A callee that is sent `callPipelineOptional` returns no `callPipeline` for a result that cannot
// be pipelined on, where it otherwise returns an empty object for calls on the result to fail on.
// A call pipelined on such a result then fails in the RPC system instead, with an error that says
// nothing useful to the application. This keeps what is needed to send the call again, marked
// `onResultWithoutPipeline`, to the capability that returned the result, which then fails it on
// an empty object, as a callee that returns a `callPipeline` for such a result does.
//
// Only a call that was sent with `callPipelineOptional` can come back without a pipeline, so only
// calls pipelined on such a call are tracked this way.
class JsRpcPipelinedCall final: public kj::Refcounted {
 public:
  using Response = capnp::Response<rpc::JsRpcTarget::CallResults>;

  // The call that a pipelined call is made on the result of.
  struct Target {
    // Resolves when the call returns: to whether it returned a `callPipeline`, or to true if it
    // failed.
    kj::Promise<bool> returnedPipeline;

    // The capability that the call was sent on, with `callPipelineOptional`.
    rpc::JsRpcTarget::Client sentOn;

    // The call itself, if it was pipelined as well.
    kj::Maybe<kj::Rc<JsRpcPipelinedCall>> pipelinedCall;
  };

  // `callerSpanContext` is what the call carries as CallParams.callerSpanContext.
  JsRpcPipelinedCall(Target target,
      kj::Array<kj::String> methodPath,
      JsRpcOperation operation,
      kj::Maybe<tracing::SpanContext> callerSpanContext);

  // Waits for `sent`, which is `call` as it was sent. If it fails, and `call` or a call before it
  // in the chain was made on a result with no pipeline, resolves to the outcome of that earlier
  // call made on an empty object instead: the calls after it never ran, and fail with its error.
  static kj::Promise<Response> orFailAsOnEmptyObject(
      kj::Rc<JsRpcPipelinedCall> call, kj::Promise<Response> sent);

  // Waits for `pushed`: the delivery of arguments of `call` that were pushed ahead of it, to the
  // capability that it was sent on (see JsValue.ExternalPusher). If `call` or a call before it in
  // the chain was made on a result with no pipeline, there was nothing to push to either, and the
  // push fails as the call first does. This never settles then, since `call` fails with the
  // error to report. Any other failure is passed on.
  static kj::Promise<void> unlessCallFailsOnEmptyObject(
      kj::Rc<JsRpcPipelinedCall> call, kj::Promise<void> pushed);

  kj::Rc<JsRpcPipelinedCall> addRef() {
    return addRefToThis();
  }

 private:
  kj::ForkedPromise<bool> targetReturnedPipeline;
  rpc::JsRpcTarget::Client targetSentOn;
  kj::Maybe<kj::Rc<JsRpcPipelinedCall>> targetCall;
  kj::Array<kj::String> methodPath;
  JsRpcOperation operation;
  kj::Maybe<tracing::SpanContext> callerSpanContext;

  // Resolves to the first call, of this one and then the calls before it in the chain, that was
  // made on a result with no pipeline. Waits for each call's target to return in turn.
  kj::Promise<kj::Maybe<JsRpcPipelinedCall&>> findCallOnResultWithoutPipeline();

  // Sends the call again, to the capability that its target was sent on, marked
  // `onResultWithoutPipeline`.
  kj::Promise<Response> sendForEmptyObject();
};

}  // namespace workerd::api
