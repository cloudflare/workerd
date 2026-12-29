// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <kj/array.h>
#include <kj/debug.h>
#include <kj/exception.h>
#include <kj/string.h>

namespace workerd::jsg {

#define JSG_EXCEPTION(jsErrorType) JSG_ERROR_##jsErrorType
#define JSG_DOM_EXCEPTION(name) "jsg.DOMException(" name ")"
#define JSG_INTERNAL_DOM_EXCEPTION(name) "jsg-internal.DOMException(" name ")"

#define JSG_ERROR_DOMOperationError JSG_DOM_EXCEPTION("OperationError")
#define JSG_ERROR_DOMDataError JSG_DOM_EXCEPTION("DataError")
#define JSG_ERROR_DOMDataCloneError JSG_DOM_EXCEPTION("DataCloneError")
#define JSG_ERROR_DOMInvalidAccessError JSG_DOM_EXCEPTION("InvalidAccessError")
#define JSG_ERROR_DOMInvalidStateError JSG_DOM_EXCEPTION("InvalidStateError")
#define JSG_ERROR_DOMInvalidCharacterError JSG_DOM_EXCEPTION("InvalidCharacterError")
#define JSG_ERROR_DOMNotSupportedError JSG_DOM_EXCEPTION("NotSupportedError")
#define JSG_ERROR_DOMSyntaxError JSG_DOM_EXCEPTION("SyntaxError")
#define JSG_ERROR_DOMTimeoutError JSG_DOM_EXCEPTION("TimeoutError")
#define JSG_ERROR_DOMTypeMismatchError JSG_DOM_EXCEPTION("TypeMismatchError")
#define JSG_ERROR_DOMQuotaExceededError JSG_DOM_EXCEPTION("QuotaExceededError")
#define JSG_ERROR_DOMAbortError JSG_DOM_EXCEPTION("AbortError")
#define JSG_ERROR_DOMNotFoundError JSG_DOM_EXCEPTION("NotFoundError")

#define JSG_ERROR_TypeError "jsg.TypeError"
#define JSG_ERROR_Error "jsg.Error"
#define JSG_ERROR_RangeError "jsg.RangeError"

#define JSG_ERROR_InternalDOMOperationError JSG_INTERNAL_DOM_EXCEPTION("OperationError")

#define JSG_KJ_EXCEPTION(type, jsErrorType, ...)                                                   \
  kj::Exception(kj::Exception::Type::type, __FILE__, __LINE__,                                     \
      kj::str(JSG_EXCEPTION(jsErrorType) ": ", __VA_ARGS__))

#define JSG_ASSERT(cond, jsErrorType, ...)                                                         \
  KJ_ASSERT(cond, kj::str(JSG_EXCEPTION(jsErrorType) ": ", ##__VA_ARGS__))

// Asserts if the method is compatible with v8 fast api
#define JSG_ASSERT_FASTAPI(Method)                                                                 \
  static_assert(isFastApiCompatible<Method>, "Method is not v8 fast api compatible");

#define JSG_REQUIRE(cond, jsErrorType, ...)                                                        \
  KJ_REQUIRE(cond, kj::str(JSG_EXCEPTION(jsErrorType) ": ", ##__VA_ARGS__))
// Unlike KJ_REQUIRE, JSG_REQUIRE passes all message arguments through kj::str which makes it
// "prettier". This does have some implications like if there's only string literal arguments then
// there's an unnecessary heap copy. More importantly none of the expressions you pass in end up in
// the resultant string AND you are responsible for formatting the resultant string. For example,
// KJ_REQUIRE(false, "some message", x) formats it like "some message; x = 5". The "equivalent" via
// this macro would be JSG_REQUIRE(false, "some message ", x); which would yield a string like
// "some message 5" (or JSG_REQUIRE(false, "some message; x = ", x) if you wanted identical output,
// but then why not use KJ_REQUIRE).

#define JSG_DTOR_REQUIRE(cond, jsErrorType, ...)                                                   \
  KJ_DTOR_REQUIRE(cond, kj::str(JSG_EXCEPTION(jsErrorType) ": ", ##__VA_ARGS__))
// JSG_REQUIRE + KJ_DTOR_REQUIRE: for destructors (and code called from destructors). If the stack
// is already unwinding, a failure is logged instead of thrown. See KJ_DTOR_* in kj/debug.h.

#define JSG_REQUIRE_NONNULL(value, jsErrorType, ...)                                               \
  KJ_REQUIRE_NONNULL(value, kj::str(JSG_EXCEPTION(jsErrorType) ": ", ##__VA_ARGS__))
// JSG_REQUIRE + KJ_REQUIRE_NONNULL.

#define JSG_FAIL_REQUIRE(jsErrorType, ...)                                                         \
  KJ_FAIL_REQUIRE(kj::str(JSG_EXCEPTION(jsErrorType) ": ", ##__VA_ARGS__))
// JSG_REQUIRE + KJ_FAIL_REQUIRE

// These are passthrough functions to KJ. We expect the error string to be
// surfaced to the application.

#define _JSG_INTERNAL_REQUIRE(cond, jsErrorType, ...)                                              \
  do {                                                                                             \
    try {                                                                                          \
      KJ_REQUIRE(cond, jsErrorType ": Cloudflare internal error.");                                \
    } catch (kj::Exception & e) {                                                                  \
      KJ_LOG(ERROR, e, ##__VA_ARGS__);                                                             \
      throw kj::mv(e);                                                                             \
    }                                                                                              \
  } while (0)

#define _JSG_INTERNAL_REQUIRE_NONNULL(value, jsErrorType, ...)                                     \
  ([&]() -> decltype(auto) {                                                                       \
    try {                                                                                          \
      return KJ_REQUIRE_NONNULL(value, jsErrorType ": Cloudflare internal error.");                \
    } catch (kj::Exception & e) {                                                                  \
      KJ_LOG(ERROR, e, ##__VA_ARGS__);                                                             \
      throw kj::mv(e);                                                                             \
    }                                                                                              \
  }())

#define _JSG_INTERNAL_FAIL_REQUIRE(jsErrorType, ...)                                               \
  do {                                                                                             \
    try {                                                                                          \
      KJ_FAIL_REQUIRE(jsErrorType ": Cloudflare internal error.");                                 \
    } catch (kj::Exception & e) {                                                                  \
      KJ_LOG(ERROR, e, ##__VA_ARGS__);                                                             \
      throw kj::mv(e);                                                                             \
    }                                                                                              \
  } while (0)

// Given a KJ exception's description, strips any leading "remote exception: " prefixes.
kj::StringPtr stripRemoteExceptionPrefix(kj::StringPtr internalMessage);

// Expose non-JSG Cap'n Proto RPC failures as remote JS Errors. Preserve existing JSG errors,
// including internal errors whose messages must stay hidden.
void wrapCapnpRpcException(kj::Exception& exception);

// Hide an already logged failure from the caller without losing its exception type or details.
void redactInternalRequestError(kj::Exception& exception);

// Diagnostic context must not become part of a message shown to JavaScript.
void appendInternalErrorContext(kj::Exception& exception, kj::Maybe<kj::StringPtr> context);

// Given a KJ exception's description, returns whether it contains a tunneled exception that could
// be converted back to JavaScript via exceptionToJs().
bool isTunneledException(kj::StringPtr internalMessage);

// Marks `exception` as having come from another Worker or Durable Object (see
// TunneledErrorType::isFromRemote): strips any leading "remote exception: " prefixes from its
// description and prefixes "remote.". A description that already has "remote." after those
// prefixes is kept as it is, so an error passed on by several Workers is marked only once.
void addRemoteExceptionPrefix(kj::Exception& exception);

// addRemoteExceptionPrefix() if `exception` is tunneled (isTunneledException()). This is how a JS
// RPC call and a tail event mark a failure they pass back to their caller.
void addRemoteExceptionPrefixIfTunneled(kj::Exception& exception);

// Given a KJ exception's description, returns whether it contains the magic constant that indicates
// the exception is the script's fault and isn't worth logging.
bool isDoNotLogException(kj::StringPtr internalMessage);

// Log an exception ala LOG_EXCEPTION, but only if it is worth logging and not a tunneled exception.
#define LOG_EXCEPTION_IF_INTERNAL(context, exception)                                              \
  if (!jsg::isTunneledException(exception.getDescription()) &&                                     \
      !jsg::isDoNotLogException(exception.getDescription())) {                                     \
    LOG_EXCEPTION(context, exception);                                                             \
  }

struct TunneledErrorType {
  // The original error message stripped of prefixes.
  kj::StringPtr message;

  // Was this error prefixed by JSG already?
  bool isJsgError;

  // Is this error internal? If so, the error message should be logged to syslog and hidden from
  // the app.
  bool isInternal;

  // Was the error tunneled from either a worker or an actor?
  bool isFromRemote;

  // Was the error created because a durable object is broken?
  bool isDurableObjectReset;

  // Does the error contain the "worker_do_not_log" magic constant?
  bool isDoNotLogException;
};

TunneledErrorType tunneledErrorType(kj::StringPtr internalMessage);

// Annotate `exception`'s description with `brokennessReason` unless it already carries a
// "broken." or "remote.broken." prefix.
void annotateBroken(kj::Exception& exception, kj::StringPtr brokennessReason);

// Cache operations strip RPC transport prefixes. Only a regular flush preserves an existing
// brokenness reason. SQLite failures keep the original description, including any prefixes.
enum class OutputGateFailure { CACHE_FLUSH, CACHE_DELETE_ALL, SQLITE };
void annotateOutputGateBroken(kj::Exception& exception, OutputGateFailure failure);

// If `exception`'s description carries a JSG error prefix, replace it with the stripped inner
// message from `tunneledErrorType()`.
void unwrapJsgException(kj::Exception& exception);

// Returns true if the exception description originated from user code throwing inside
// blockConcurrencyWhile. Handles any leading "remote." prefixes transparently.
bool isExceptionFromInputGateBroken(kj::StringPtr description);

constexpr kj::Exception::DetailTypeId EXCEPTION_IS_USER_ERROR = 0x82aff7d637c30e47ull;

// Marks a failure as transient, so the operation is worth retrying. isRetryable() already treats
// every DISCONNECTED failure as transient, so the marker only changes retries for other types. It
// says nothing about whether a retry is safe: for actor calls, delivery markers such as
// REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID decide that. Unrelated to `retryable()` in
// `cloudflare:durable-objects`, which marks a method as safe to run more than once. The payload
// is a zero-length array (marker only).
constexpr kj::Exception::DetailTypeId EXCEPTION_IS_TRANSIENT = 0xb9e1d0c9dba8b3bbull;

inline void markTransient(kj::Exception& exception) {
  exception.setDetail(EXCEPTION_IS_TRANSIENT, kj::heapArray<kj::byte>(0));
}

// Whether the operation that failed with `exception` is worth retrying. DISCONNECTED exceptions are
// retryable by convention; EXCEPTION_IS_TRANSIENT extends that to other types. JavaScript sees
// these errors with `retryable` set to true.
inline bool isRetryable(const kj::Exception& exception) {
  return exception.getType() == kj::Exception::Type::DISCONNECTED ||
      exception.getDetail(EXCEPTION_IS_TRANSIENT) != kj::none;
}

// Set by kj-hyper (src/rust/cxx/kj-hyper/client.rs) on a request's failure when the response head
// didn't parse. The payload is the reason, as UTF-8.
constexpr kj::Exception::DetailTypeId INVALID_RESPONSE_DETAIL_ID = 0xb1fc133636df86e3ull;

// Set by kj-hyper on a request's failure when the connection for it couldn't be made, for example
// because its host didn't resolve or its TLS handshake failed. The payload is the cause, as UTF-8.
constexpr kj::Exception::DetailTypeId CONNECT_FAILED_DETAIL_ID = 0x4356f6737342b412ull;

// Set when a Durable Object execution was terminated by a call to state.abort().
constexpr kj::Exception::DetailTypeId EXCEPTION_DURABLE_OBJECT_ABORT = 0x2900166d61b404a7ull;

// Set when a Durable Object abort should terminate the current alarm without retrying it.
constexpr kj::Exception::DetailTypeId EXCEPTION_DURABLE_OBJECT_ABORT_NO_RETRY =
    0xff8bb5686c6156deull;

// Set on an actor-call failure for an attempt that definitely did not enter user code. Such
// failures are safe to retry if they are retryable (see isRetryable()); the caller decides whether
// to reuse the logical call's token based on earlier attempts. Set by an embedder's pre-delivery
// routing failure paths and by rejections before user code; read by the caller-side actor-call
// classifier. The payload is a zero-length array (marker only).
constexpr kj::Exception::DetailTypeId REQUEST_NOT_DELIVERED_TO_ACTOR_DETAIL_ID =
    0x1a07d0b6559baea6ull;

inline void markActorRequestNotDelivered(kj::Exception& exception) {
  exception.setDetail(REQUEST_NOT_DELIVERED_TO_ACTOR_DETAIL_ID, kj::heapArray<kj::byte>(0));
}

// Set on a failure that is known to have occurred AFTER the call reached the actor (user code may
// have run). Must not be retried as a delivery failure. Set at the receiving entrypoint's actor
// catch so it survives the internal-exception description rewrite and serializes back across the RPC
// boundary. The payload is a zero-length array (marker only).
constexpr kj::Exception::DetailTypeId REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID = 0x7f6e0bece261e8eeull;

// Where an actor call stood when it failed, for the caller-side actor-call classifier.
enum class ActorDeliveryPosition {
  // The call had reached the actor, so user code may have run. It must not be retried as a
  // delivery failure.
  MAY_HAVE_RUN_USER_CODE,
  // The call never reached the actor, so it is safe to retry.
  NOT_DELIVERED,
};

inline void setActorDeliveryPosition(kj::Exception& exception, ActorDeliveryPosition position) {
  exception.releaseDetail(REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID);
  exception.releaseDetail(REQUEST_NOT_DELIVERED_TO_ACTOR_DETAIL_ID);
  switch (position) {
    case ActorDeliveryPosition::MAY_HAVE_RUN_USER_CODE:
      exception.setDetail(REQUEST_DELIVERED_TO_ACTOR_DETAIL_ID, kj::heapArray<kj::byte>(0));
      return;
    case ActorDeliveryPosition::NOT_DELIVERED:
      markActorRequestNotDelivered(exception);
      return;
  }
  KJ_UNREACHABLE;
}

// Set when an actor invocation is rejected before its handler or method runs because its retry
// token could not be claimed. The actor constructor may already have run. This distinguishes a
// terminal claim rejection from other delivery failures. The payload is a zero-length array (marker
// only).
constexpr kj::Exception::DetailTypeId ACTOR_RETRY_CLAIM_REJECTED_DETAIL_ID = 0x6fb3a97323600af2ull;

// Set when a draining predecessor rejects an actor invocation before its handler or method runs.
// The caller can retry the request against the replacement actor. The payload is a zero-length
// array (marker only).
constexpr kj::Exception::DetailTypeId ACTOR_PREDECESSOR_REJECTED_DETAIL_ID = 0xaef1c0c972f21fe7ull;

// A predecessor rejection keeps its not-delivered marker even though the receiving entrypoint has
// delivered the request, because the handler or method never ran.
inline bool isActorPredecessorRejection(const kj::Exception& exception) {
  return exception.getDetail(ACTOR_PREDECESSOR_REJECTED_DETAIL_ID) != kj::none &&
      exception.getDetail(REQUEST_NOT_DELIVERED_TO_ACTOR_DETAIL_ID) != kj::none;
}

struct JsErrorDescription;

struct ExceptionToJsOptions {
  // When ignoreDetail is true, tells kjExceptionToJs() to ignore any serialized
  // exception detail in the kj::Exception.
  bool ignoreDetail = false;

  // When trusted is true and the kj::Exception has a serialized exception detail, the
  // stack will be included in the deserialized error if it is available. When false,
  // the stack will be omitted.
  bool trusted = false;

  // If the deserialized exception detail is not an object, then it will be ignored
  // and we will fall back to constructing a new error object. The default is true
  // to preserve existing behavior, but setting this to false may be useful in some
  // cases. When false, the kjExceptionToJs() might return a non-object value.
  bool allowNonObjects = false;

  // Set to how describeAsJsError() described the exception, if it did. An internal exception was
  // logged then, under the internal error id that the description's message refers to, so the
  // error's message refers to the same id and the exception is not logged or reported again.
  kj::Maybe<const JsErrorDescription&> alreadyDescribed;

  // Suppress reporting for explicit conversions requested by JavaScript, such as toError().
  bool suppressInternalExceptionLog = false;
};

}  // namespace workerd::jsg
