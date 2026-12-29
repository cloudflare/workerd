// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "per-isolate-native-ops.h"

#include <workerd/api/abort-bootstrap.h>
#include <workerd/api/basics.h>
#include <workerd/api/bootstrap-utils.h>
#include <workerd/api/cache.h>
#include <workerd/api/compression.h>
#include <workerd/api/crypto/crypto.h>
#include <workerd/api/crypto/digest-bootstrap.h>
#include <workerd/api/encoding.h>
#include <workerd/api/entrypoints-bootstrap.h>
#include <workerd/api/event-target-bootstrap.h>
#include <workerd/api/filesystem-bootstrap.h>
#ifdef WORKERD_FUZZILLI
#include <workerd/api/fuzzilli.h>
#endif
#include <workerd/api/global-scope.h>
#include <workerd/api/navigator-bootstrap.h>
#include <workerd/api/per-isolate-bootstrap.h>
#include <workerd/api/performance-bootstrap.h>
#include <workerd/api/request-io.h>
#include <workerd/api/scheduler-bootstrap.h>
#include <workerd/api/scheduler.h>
#include <workerd/api/url-bootstrap.h>
#include <workerd/api/urlpattern-bootstrap.h>
#include <workerd/io/features.h>
#include <workerd/io/io-context.h>
#include <workerd/jsg/jsg.h>
#include <workerd/jsg/jsvalue.h>
#include <workerd/jsg/ser.h>
#include <workerd/jsg/setup.h>
#include <workerd/jsg/util.h>
#include <workerd/util/autogate.h>

// The ops are plain V8 functions rather than JSG types, so that creating them relies on nothing
// that the bootstrap might run before, such as the type wrapper. The api layer keeps the knowledge
// behind an op, such as newCompressionCodec's, and an op's callback may use the type wrapper when
// it is called, through jsg::Lock's type-handler lookup.

namespace workerd {

namespace {

#define VALUE_METHOD_MAP(V)                                                                        \
  V(ArrayBuffer)                                                                                   \
  V(ArrayBufferView)                                                                               \
  V(DataView)                                                                                      \
  V(Promise)                                                                                       \
  V(Proxy)                                                                                         \
  V(SharedArrayBuffer)                                                                             \
  V(Uint8Array)

#define V(type)                                                                                    \
  static void Is##type(const v8::FunctionCallbackInfo<v8::Value>& args) {                          \
    args.GetReturnValue().Set(args[0]->Is##type());                                                \
  }                                                                                                \
  static bool Is##type##FastApi(v8::Local<v8::Value> unused, v8::Local<v8::Value> value) {         \
    return value->Is##type();                                                                      \
  }                                                                                                \
  static const v8::CFunction fast_is_##type##_ = v8::CFunction::Make(Is##type##FastApi);

VALUE_METHOD_MAP(V)
#undef V

// The elements of `array`, read once each, in order. A getter on an element runs. The array must
// have every element below its length: at the first it lacks, which a getter may have deleted,
// this throws a TypeError naming `op`. So what this allocates is in proportion to what the array
// holds, not to its length, which a sparse array can set near 2^32.
static v8::LocalVector<v8::Value> requireElements(
    jsg::Lock& js, jsg::JsArray array, kj::StringPtr op) {
  v8::Local<v8::Array> handle = array;
  v8::LocalVector<v8::Value> elements(js.v8Isolate);
  for (auto i: kj::zeroTo(array.size())) {
    JSG_REQUIRE(jsg::check(handle->HasRealIndexedProperty(js.v8Context(), i)), TypeError, op,
        "() expects an array without holes.");
    elements.push_back(array.get(js, i));
  }
  return elements;
}

static void IsAnyArrayBuffer(const v8::FunctionCallbackInfo<v8::Value>& args) {
  args.GetReturnValue().Set(args[0]->IsArrayBuffer() || args[0]->IsSharedArrayBuffer());
}

static bool IsAnyArrayBufferFastApi(v8::Local<v8::Value> unused, v8::Local<v8::Value> value) {
  return value->IsArrayBuffer() || value->IsSharedArrayBuffer();
}

static const v8::CFunction fast_is_any_array_buffer_ = v8::CFunction::Make(IsAnyArrayBufferFastApi);

static void MarkPromiseHandled(const v8::FunctionCallbackInfo<v8::Value>& args) {
  if (args[0]->IsPromise()) {
    args[0].As<v8::Promise>()->MarkAsHandled();
  }
}

static void MarkPromiseHandledFastApi(v8::Local<v8::Value> unused, v8::Local<v8::Value> value) {
  if (value->IsPromise()) {
    value.As<v8::Promise>()->MarkAsHandled();
  }
}

static void GetApiSymbol(const v8::FunctionCallbackInfo<v8::Value>& args) {
  // liftKj converts a thrown kj/jsg exception (the validation TypeError below) into a JS
  // exception; without it the raw callback would let it escape and take down the process.
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto name = jsg::JsValue(args[0]);
    auto str = JSG_REQUIRE_NONNULL(
        name.tryCast<jsg::JsString>(), TypeError, "getApiSymbol() expects a string argument");
    return v8::Symbol::ForApi(args.GetIsolate(), str);
  });
}

// Creates the native digest object backing the TypeScript DigestStream. Unlike
// its neighbors this allocates and can throw (an unrecognized algorithm name
// raises a DOMNotSupportedError), so it is registered as a plain method rather
// than a fast-API call, and needs liftKj to turn a thrown kj::Exception into a
// JS exception.
static void CreateDigestContext(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args.GetIsolate(), [&] {
    auto& js = jsg::Lock::from(args.GetIsolate());
    js.withinHandleScope([&] {
      auto name = jsg::JsValue(args[0]);
      auto str = JSG_REQUIRE_NONNULL(name.tryCast<jsg::JsString>(), TypeError,
          "createDigestContext() expects a string argument");
      // BooleanValue() is ToBoolean, which runs no JavaScript whatever the argument.
      auto toWellFormed = api::ToWellFormed(args[1]->BooleanValue(args.GetIsolate()));
      args.GetReturnValue().Set(
          v8::Local<v8::Value>(api::createDigestContext(js, str.toString(js), toWellFormed)));
    });
  });
}

// Creates the native write context backing the TypeScript
// FileSystemWritableFileStream. Like CreateDigestContext this allocates and can
// throw -- a DOMException when the file cannot be opened, a TypeError when the
// receiver is not a FileSystemFileHandle -- so it is a plain method rather than a
// fast-API call, and needs liftKj.
static void CreateFileSystemWriteContext(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args.GetIsolate(), [&] {
    auto& js = jsg::Lock::from(args.GetIsolate());
    js.withinHandleScope([&] {
      // BooleanValue() is ToBoolean, which runs no JavaScript whatever the argument.
      auto keepExistingData = api::KeepExistingData(args[1]->BooleanValue(args.GetIsolate()));
      args.GetReturnValue().Set(v8::Local<v8::Value>(
          api::createFileSystemWriteContext(js, jsg::JsValue(args[0]), keepExistingData)));
    });
  });
}

// Registers a DOM abort algorithm on an AbortSignal (see abort-bootstrap.h). Plain
// method: it allocates and can throw.
static void AddAbortAlgorithm(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args.GetIsolate(), [&] {
    auto& js = jsg::Lock::from(args.GetIsolate());
    js.withinHandleScope([&] {
      args.GetReturnValue().Set(v8::Local<v8::Value>(
          api::addAbortAlgorithmForBootstrap(js, jsg::JsValue(args[0]), jsg::JsValue(args[1]))));
    });
  });
}

// Whether an AbortSignal has aborted, or undefined for anything else (see abort-bootstrap.h).
// Plain method: it allocates.
static void GetAborted(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return v8::Local<v8::Value>(api::getAbortedForBootstrap(js, jsg::JsValue(args[0])));
  });
}

// Aborts an AbortSignal with the reason as given (see abort-bootstrap.h). Plain method: it runs
// JavaScript and can throw.
static void SignalAbort(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args.GetIsolate(), [&] {
    auto& js = jsg::Lock::from(args.GetIsolate());
    js.withinHandleScope(
        [&] { api::signalAbortForBootstrap(js, jsg::JsValue(args[0]), jsg::JsValue(args[1])); });
  });
}

// scheduler.wait() once the TypeScript layer has converted its arguments (see
// scheduler-bootstrap.h). Plain method: it allocates and can throw.
static void SchedulerWait(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    JSG_REQUIRE(args[0]->IsNumber(), TypeError, "wait() expects a number");
    return v8::Local<v8::Value>(api::schedulerWaitForBootstrap(
        js, args[0].As<v8::Number>()->Value(), jsg::JsValue(args[1])));
  });
}

// The EventTarget seam (see event-target-bootstrap.h). Plain methods: they allocate, can throw,
// and some call back into JavaScript.
static void SetListenerCountHook(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args.GetIsolate(), [&] {
    auto& js = jsg::Lock::from(args.GetIsolate());
    js.withinHandleScope([&] {
      api::EventTargetBootstrap::setListenerCountHook(
          js, jsg::JsValue(args[0]), jsg::JsValue(args[1]), jsg::JsValue(args[2]));
    });
  });
}

static void GetEventHandlerAttribute(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args.GetIsolate(), [&] {
    auto& js = jsg::Lock::from(args.GetIsolate());
    js.withinHandleScope([&] {
      args.GetReturnValue().Set(
          v8::Local<v8::Value>(api::EventTargetBootstrap::getEventHandlerAttribute(
              js, jsg::JsValue(args[0]), jsg::JsValue(args[1]))));
    });
  });
}

static void SetEventHandlerAttribute(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args.GetIsolate(), [&] {
    auto& js = jsg::Lock::from(args.GetIsolate());
    js.withinHandleScope([&] {
      api::EventTargetBootstrap::setEventHandlerAttribute(
          js, jsg::JsValue(args[0]), jsg::JsValue(args[1]), jsg::JsValue(args[2]));
    });
  });
}

static void DispatchEvent(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args.GetIsolate(), [&] {
    auto& js = jsg::Lock::from(args.GetIsolate());
    js.withinHandleScope([&] {
      // BooleanValue() is ToBoolean, which runs no JavaScript whatever the argument.
      auto report = api::ReportListenerExceptions(args[2]->BooleanValue(args.GetIsolate()));
      args.GetReturnValue().Set(v8::Local<v8::Value>(api::EventTargetBootstrap::dispatchEvent(
          js, jsg::JsValue(args[0]), jsg::JsValue(args[1]), report)));
    });
  });
}

static void ReportListenerError(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    api::EventTargetBootstrap::reportListenerError(js, jsg::JsValue(args[0]));
    return v8::Local<v8::Value>(js.undefined());
  });
}

static void CreateTrustedMessageEvent(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args.GetIsolate(), [&] {
    auto& js = jsg::Lock::from(args.GetIsolate());
    js.withinHandleScope([&] {
      args.GetReturnValue().Set(
          v8::Local<v8::Value>(api::EventTargetBootstrap::createTrustedMessageEvent(js,
              jsg::JsValue(args[0]), jsg::JsValue(args[1]), jsg::JsValue(args[2]),
              jsg::JsValue(args[3]), jsg::JsValue(args[4]))));
    });
  });
}

static void CreateTrustedEvent(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return v8::Local<v8::Value>(
        api::EventTargetBootstrap::createTrustedEvent(js, jsg::JsValue(args[0])));
  });
}

static void CreateTrustedOpenEvent(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return v8::Local<v8::Value>(api::EventTargetBootstrap::createTrustedOpenEvent(js));
  });
}

static void CreateTrustedErrorEvent(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return v8::Local<v8::Value>(
        api::EventTargetBootstrap::createTrustedErrorEvent(js, jsg::JsValue(args[0])));
  });
}

// The adoption of C++ event targets and events by the TypeScript EventTarget and Event (see
// event-target-bootstrap.h). Plain methods: they allocate, and nativeListenerCountChanged() can
// throw.
static void DescribeNativeTarget(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return v8::Local<v8::Value>(
        api::EventTargetBootstrap::describeNativeTarget(js, jsg::JsValue(args[0])));
  });
}

static void NativeListenerCountChanged(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    api::EventTargetBootstrap::nativeListenerCountChanged(
        js, jsg::JsValue(args[0]), jsg::JsValue(args[1]), jsg::JsValue(args[2]));
    return v8::Local<v8::Value>(js.undefined());
  });
}

static api::ServiceWorkerGlobalScope& currentGlobalScope(jsg::Lock& js) {
  auto context = js.v8Context();
  return jsg::extractInternalPointer<api::ServiceWorkerGlobalScope, true>(
      js.v8Isolate, context, context->Global(), jsg::kNonResourceWrappableTagRange);
}

// Gives the current context's global scope the number of its 'unhandledrejection' and
// 'rejectionhandled' listeners, together. Throws a TypeError if it is not a uint32.
static void RejectionListenerCountChanged(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    JSG_REQUIRE(args[0]->IsUint32(), TypeError,
        "rejectionListenerCountChanged() expects an integer count of zero or more");
    currentGlobalScope(js).setRejectionListenerCount(args[0].As<v8::Uint32>()->Value());
    return v8::Local<v8::Value>(js.undefined());
  });
}

static void DescribeNativeEvent(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return v8::Local<v8::Value>(
        api::EventTargetBootstrap::describeNativeEvent(js, jsg::JsValue(args[0])));
  });
}

static void GetNativeConstructors(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return v8::Local<v8::Value>(api::EventTargetBootstrap::getNativeConstructors(js));
  });
}

// The checks of the TypeScript entrypoint base classes' `ctx` (see entrypoints-bootstrap.h).
static void IsDurableObjectState(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return js.boolean(api::EntrypointsBootstrap::isDurableObjectState(js, jsg::JsValue(args[0])));
  });
}

static void IsExecutionContext(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return js.boolean(api::EntrypointsBootstrap::isExecutionContext(js, jsg::JsValue(args[0])));
  });
}

// The request-bound I/O handle (see request-io.h) and the helpers of bootstrap-utils.h. Plain
// methods: they allocate and can throw.
static void CreateRequestIo(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return v8::Local<v8::Value>(api::RequestIo::createForBootstrap(js));
  });
}

static void IsFetcher(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return js.boolean(api::BootstrapUtils::isFetcher(js, jsg::JsValue(args[0])));
  });
}

static void ParseUrl(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return v8::Local<v8::Value>(api::BootstrapUtils::parseUrl(js, jsg::JsValue(args[0])));
  });
}

static void UrlParse(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return v8::Local<v8::Value>(api::UrlBootstrap::parse(
        js, jsg::JsValue(args[0]), jsg::JsValue(args[1]), jsg::JsValue(args[2])));
  });
}

static void UrlCanParse(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return js.boolean(
        api::UrlBootstrap::canParse(js, jsg::JsValue(args[0]), jsg::JsValue(args[1])));
  });
}

static void UrlUpdate(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return v8::Local<v8::Value>(api::UrlBootstrap::update(js, jsg::JsValue(args[0]),
        jsg::JsValue(args[1]), jsg::JsValue(args[2]), jsg::JsValue(args[3])));
  });
}

static void UrlOrigin(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return v8::Local<v8::Value>(api::UrlBootstrap::origin(js, jsg::JsValue(args[0])));
  });
}

static void CreateLegacyUrl(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return v8::Local<v8::Value>(
        api::UrlBootstrap::createLegacyUrl(js, jsg::JsValue(args[0]), jsg::JsValue(args[1])));
  });
}

static void TryCreateLegacyUrl(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return v8::Local<v8::Value>(
        api::UrlBootstrap::tryCreateLegacyUrl(js, jsg::JsValue(args[0]), jsg::JsValue(args[1])));
  });
}

static void CreateLegacySearchParams(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return v8::Local<v8::Value>(api::UrlBootstrap::createLegacySearchParams(js));
  });
}

static void UrlPatternCompile(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return v8::Local<v8::Value>(api::UrlPatternBootstrap::compile(
        js, jsg::JsValue(args[0]), jsg::JsValue(args[1]), jsg::JsValue(args[2])));
  });
}

static void UrlPatternProcessInit(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return v8::Local<v8::Value>(api::UrlPatternBootstrap::processInit(js, jsg::JsValue(args[0])));
  });
}

static void LegacyUrlPatternCompile(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return v8::Local<v8::Value>(api::UrlPatternBootstrap::compileLegacy(
        js, jsg::JsValue(args[0]), jsg::JsValue(args[1]), jsg::JsValue(args[2])));
  });
}

static void LegacyUrlPatternProcessInit(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return v8::Local<v8::Value>(
        api::UrlPatternBootstrap::processInitLegacy(js, jsg::JsValue(args[0])));
  });
}

static void MimeTypeParse(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return v8::Local<v8::Value>(api::BootstrapUtils::mimeTypeParse(js, jsg::JsValue(args[0])));
  });
}

static void MimeTypeSerialize(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return v8::Local<v8::Value>(api::BootstrapUtils::mimeTypeSerialize(
        js, jsg::JsValue(args[0]), jsg::JsValue(args[1]), jsg::JsValue(args[2])));
  });
}

// The second argument is `true` to decode (atob()); anything else encodes (btoa()).
static void Base64(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto decode = args[1]->IsTrue() ? api::Base64Decode::YES : api::Base64Decode::NO;
    return v8::Local<v8::Value>(api::BootstrapUtils::base64(js, jsg::JsValue(args[0]), decode));
  });
}

// The native half of the TypeScript Navigator (see navigator-bootstrap.h).
static void CreateNavigatorNative(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return v8::Local<v8::Value>(api::createNavigatorNative(js));
  });
}

static void ReadableStreamState(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return v8::Local<v8::Value>(
        api::BootstrapUtils::readableStreamState(js, jsg::JsValue(args[0])));
  });
}

// Returns the first argument as the C++ streams implementation delivers a reason that it passes
// through a KJ exception, such as an abort or cancel reason that crosses to the other half of an
// internal stream: re-created by jsg's conversions, which make any value an Error and honor
// enhanced_error_serialization. With the second argument true, it is a cancel reason, which
// defaults as reasonToException() in streams/internal.c++ does: undefined becomes an Error "Stream
// was cancelled.". The TypeScript streams implementation calls it without spec_compliant_streams.
static void TunnelStreamReason(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto reason = jsg::JsValue(args[0]);
    if (args[1]->IsTrue() && reason.isUndefined()) {
      // Not KJ_EXCEPTION, which would add the description's source location to the message.
      return js
          .exceptionToJs(kj::Exception(kj::Exception::Type::FAILED, __FILE__, __LINE__,
              kj::str(JSG_EXCEPTION(Error) ": Stream was cancelled.")))
          .getHandle(js);
    }
    return js.exceptionToJs(js.exceptionToKj(reason)).getHandle(js);
  });
}

// Structured-clones a MessagePort message as postMessage() does: transfers the elements of the
// second argument, an array without holes (the serializer's rules: an ArrayBuffer or a view's
// buffer transfers, any other object is a DataCloneError, a primitive a TypeError), serializes the
// message (which can throw a DataCloneError, and runs any getters on it), rejects a
// SharedArrayBuffer anywhere in it, and returns the deserialized copy.
static void CloneMessageData(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto list = JSG_REQUIRE_NONNULL(jsg::JsValue(args[1]).tryCast<jsg::JsArray>(), TypeError,
        "cloneMessageData() expects an array to transfer.");
    auto elements = requireElements(js, list, "cloneMessageData"_kj);
    jsg::Serializer ser(js);
    for (auto element: elements) {
      ser.transfer(js, jsg::JsValue(element));
    }
    ser.write(js, jsg::JsValue(args[0]));
    // Checked before release(), so a refused message leaves the transferred buffers attached.
    JSG_REQUIRE(!ser.hasSharedArrayBuffers(), TypeError,
        "SharedArrayBuffer is unsupported with MessagePort");
    auto released = ser.release();
    jsg::Deserializer deserializer(js, released);
    return v8::Local<v8::Value>(deserializer.readValue(js));
  });
}

// Calls the function argument, with no arguments and an undefined receiver, as a reaction to an
// already-resolved promise, as jsg::Promise::then() on js.resolvedPromise() does. V8's
// Promise::Then() involves no species lookup, so scheduling runs no user code. If the function
// throws, the reaction's promise rejects, and the rejection is reported as unhandled.
static void QueueReaction(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto fn = JSG_REQUIRE_NONNULL(jsg::JsValue(args[0]).tryCast<jsg::JsFunction>(), TypeError,
        "queueReaction() expects a function");
    auto context = js.v8Context();
    auto resolver = jsg::check(v8::Promise::Resolver::New(context));
    jsg::check(resolver->Resolve(context, js.undefined()));
    // The reaction's promise is dropped deliberately; see above.
    std::ignore = jsg::check(resolver->GetPromise()->Then(context, v8::Local<v8::Function>(fn)));
    return v8::Local<v8::Value>(js.undefined());
  });
}

static void ReportError(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto& global = currentGlobalScope(js);
    global.reportError(js, jsg::JsValue(args[0]));
    return v8::Local<v8::Value>(js.undefined());
  });
}

// Logs the string argument as a warning about the Worker's code, through
// IoContext::logWarningOnce(), which logs each message once per isolate. Outside a request it logs
// nothing, as the C++ streams implementation's warnings do. Throws a TypeError for a non-string.
static void LogWarningOnce(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto string = JSG_REQUIRE_NONNULL(jsg::JsValue(args[0]).tryCast<jsg::JsString>(), TypeError,
        "logWarningOnce() expects a string");
    KJ_IF_SOME(context, IoContext::tryCurrent()) {
      context.logWarningOnce(string.toString(js));
    }
    return v8::Local<v8::Value>(js.undefined());
  });
}

// Logs the string argument as a warning about the Worker's code, through jsg::Lock::logWarning(),
// every time, as the C++ EventTarget logs its warnings. Throws a TypeError for a non-string.
static void LogWarning(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto string = JSG_REQUIRE_NONNULL(
        jsg::JsValue(args[0]).tryCast<jsg::JsString>(), TypeError, "logWarning() expects a string");
    js.logWarning(string.toString(js));
    return v8::Local<v8::Value>(js.undefined());
  });
}

// The timer globals of the per-isolate bootstrap (src/per_isolate/timers.ts). Each op calls the
// method of the current context's ServiceWorkerGlobalScope that it stands for, with its arguments
// made into the jsg::Function and jsg::Arguments that JSG would make of them. The bootstrap checks
// the receiver and converts the arguments, with JSG's messages, before it calls an op, which still
// checks what it uses. Plain methods: they allocate and can throw.

static jsg::JsFunction requireFunction(jsg::JsValue value, kj::StringPtr op) {
  return JSG_REQUIRE_NONNULL(
      value.tryCast<jsg::JsFunction>(), TypeError, op, "() expects a function argument.");
}

static double requireNumber(jsg::JsValue value, kj::StringPtr op) {
  v8::Local<v8::Value> handle = value;
  JSG_REQUIRE(handle->IsNumber(), TypeError, op, "() expects a number argument.");
  return handle.As<v8::Number>()->Value();
}

// The elements of `args`, which must be an array without holes (requireElements()).
static jsg::Arguments<jsg::Value> requireArguments(
    jsg::Lock& js, jsg::JsValue args, kj::StringPtr op) {
  auto array = JSG_REQUIRE_NONNULL(
      args.tryCast<jsg::JsArray>(), TypeError, op, "() expects an array of arguments.");
  auto elements = requireElements(js, array, op);
  auto values = KJ_MAP(element, elements) { return js.v8Ref(element); };
  return jsg::Arguments<jsg::Value>(kj::mv(values));
}

// The wrappers of the jsg::Functions made of the timers' callbacks, which call a callback as those
// that JSG makes of a function argument do (FunctionWrapper in jsg/function.h): with the receiver
// they are given, and the arguments as they are.

static void callWithArguments(jsg::Lock& js,
    v8::Local<v8::Value> receiver,
    v8::Local<v8::Function> fn,
    jsg::Arguments<jsg::Value> args) {
  js.withinHandleScope([&] {
    v8::LocalVector<v8::Value> argv(js.v8Isolate);
    argv.reserve(args.size());
    for (auto& arg: args) {
      argv.push_back(arg.getHandle(js));
    }
    jsg::check(fn->Call(js.v8Context(), receiver, argv.size(), argv.data()));
  });
}

static void callWithoutArguments(
    jsg::Lock& js, v8::Local<v8::Value> receiver, v8::Local<v8::Function> fn) {
  js.withinHandleScope([&] { jsg::check(fn->Call(js.v8Context(), receiver, 0, nullptr)); });
}

// `fn` as JSG passes a function argument to ServiceWorkerGlobalScope's methods: called with the
// global as `this`.
template <typename Signature>
static jsg::Function<Signature> toJsgFunction(
    jsg::Lock& js, typename jsg::Function<Signature>::Wrapper* wrapper, jsg::JsFunction fn) {
  return jsg::Function<Signature>(wrapper, js.v8Ref<v8::Value>(js.v8Context()->Global()),
      js.v8Ref(v8::Local<v8::Function>(fn)));
}

static jsg::Function<void(jsg::Arguments<jsg::Value>)> toTimerCallback(
    jsg::Lock& js, jsg::JsFunction fn) {
  return toJsgFunction<void(jsg::Arguments<jsg::Value>)>(js, &callWithArguments, fn);
}

static const jsg::TypeHandler<jsg::Ref<api::Immediate>>& immediateHandler(jsg::Lock& js) {
  // Immediate is registered in EW_GLOBAL_SCOPE_ISOLATE_TYPES.
  return KJ_ASSERT_NONNULL(js.tryGetTypeHandler<jsg::Ref<api::Immediate>>(),
      "Immediate is missing from the isolate type list");
}

// setTimeout(callback, delayMs, args) and setInterval(callback, delayMs, args): call `callback`, a
// function, with the elements of `args`, an array, as its arguments, `delayMs` milliseconds from
// now (a number, which setTimeoutImpl() clamps), and for setInterval() every `delayMs` after.
// Return the timer's id.
static void SetTimeout(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto callback = toTimerCallback(js, requireFunction(jsg::JsValue(args[0]), "setTimeout"_kj));
    auto delayMs = requireNumber(jsg::JsValue(args[1]), "setTimeout"_kj);
    auto arguments = requireArguments(js, jsg::JsValue(args[2]), "setTimeout"_kj);
    return js.num(
        currentGlobalScope(js).setTimeout(js, kj::mv(callback), delayMs, kj::mv(arguments)));
  });
}

static void SetInterval(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto callback = toTimerCallback(js, requireFunction(jsg::JsValue(args[0]), "setInterval"_kj));
    auto delayMs = requireNumber(jsg::JsValue(args[1]), "setInterval"_kj);
    auto arguments = requireArguments(js, jsg::JsValue(args[2]), "setInterval"_kj);
    return js.num(
        currentGlobalScope(js).setInterval(js, kj::mv(callback), delayMs, kj::mv(arguments)));
  });
}

// clearTimer(id): clearTimeout() and clearInterval() of `id`, a number, which clear nothing unless
// it is a positive safe integer.
static void ClearTimer(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto id = JSG_REQUIRE_NONNULL(jsg::JsValue(args[0]).tryCast<jsg::JsNumber>(), TypeError,
        "clearTimer() expects a number argument.");
    currentGlobalScope(js).clearTimeout(js, id);
    return v8::Local<v8::Value>(js.undefined());
  });
}

// setImmediate(callback, args): calls `callback`, a function, with the elements of `args`, an
// array, as soon as possible. Returns the C++ Immediate, which node:timers' clearImmediate() also
// accepts.
static void SetImmediate(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto callback = toTimerCallback(js, requireFunction(jsg::JsValue(args[0]), "setImmediate"_kj));
    auto arguments = requireArguments(js, jsg::JsValue(args[1]), "setImmediate"_kj);
    auto immediate = currentGlobalScope(js).setImmediate(js, kj::mv(callback), kj::mv(arguments));
    return immediateHandler(js).wrap(js, kj::mv(immediate));
  });
}

// clearImmediate(value): clears `value` if it is an Immediate, and ignores anything else.
static void ClearImmediate(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    KJ_IF_SOME(immediate, immediateHandler(js).tryUnwrap(js, args[0])) {
      currentGlobalScope(js).clearImmediate(kj::mv(immediate));
    }
    return v8::Local<v8::Value>(js.undefined());
  });
}

// queueMicrotask(callback): calls `callback`, a function, with the global as `this` in a
// microtask, and reports what it throws as reportError() does.
static void QueueMicrotask(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto task = toJsgFunction<void()>(
        js, &callWithoutArguments, requireFunction(jsg::JsValue(args[0]), "queueMicrotask"_kj));
    currentGlobalScope(js).queueMicrotask(js, kj::mv(task));
    return v8::Local<v8::Value>(js.undefined());
  });
}

// The exact UTF-8 byte length of a string as TextEncoder encodes it: a lone
// surrogate counts the 3 bytes of U+FFFD. V8 computes it with simdutf. A plain
// method rather than a fast-API call, because V8 flattens the string first,
// which can allocate.
static void Utf8Length(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto str = JSG_REQUIRE_NONNULL(
        jsg::JsValue(args[0]).tryCast<jsg::JsString>(), TypeError, "utf8Length() expects a string");
    return js.num(static_cast<double>(str.utf8Length(js)));
  });
}

// The V8 private symbol of the given name (v8::Private::ForApi), as a value the bootstrap
// scripts use as a property key: `object[key]` reads or writes the slot that
// jsg::JsObject::getPrivate() and setPrivate() reach with that name, without a call into C++
// (v8::Object::GetPrivate() is that same property read). A private key is never inherited,
// reflected or seen by Proxy traps, and only code holding the key can name it. The API does
// not type a private symbol as a v8::Value, so it is handed over as a template property, as
// Node.js hands over its own.
static void GetPrivateSymbol(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto name = JSG_REQUIRE_NONNULL(jsg::JsValue(args[0]).tryCast<jsg::JsString>(), TypeError,
        "getPrivateSymbol() expects a string argument");
    v8::Local<v8::String> slot = js.strIntern("key"_kj);
    auto holder = v8::ObjectTemplate::New(js.v8Isolate);
    holder->Set(slot, v8::Private::ForApi(js.v8Isolate, name));
    return jsg::check(jsg::check(holder->NewInstance(js.v8Context()))->Get(js.v8Context(), slot));
  });
}

// A new V8 private symbol with no name (v8::Private::New), handed over as GetPrivateSymbol()
// hands over a named one. Unlike a named one, no other code can reach it by name: only code
// given the key can read or write its slot. A key a module keeps survives a startup snapshot
// together with the objects it was set on.
static void NewPrivateSymbol(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    v8::Local<v8::String> slot = js.strIntern("key"_kj);
    auto holder = v8::ObjectTemplate::New(js.v8Isolate);
    holder->Set(slot, v8::Private::New(js.v8Isolate));
    return jsg::check(jsg::check(holder->NewInstance(js.v8Context()))->Get(js.v8Context(), slot));
  });
}

// The structured clone of a value, backing the TypeScript structuredClone(). The
// second argument is undefined or an array of the objects to transfer, which the
// caller converts from the options; serialization rejects an element that is not
// transferable. Serialization can run user code (getters) and throws a
// DataCloneError for an uncloneable value. Plain method: it allocates and can
// throw.
static void StructuredClone(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    v8::LocalVector<v8::Value> elements(js.v8Isolate);
    if (!args[1]->IsUndefined()) {
      auto list = JSG_REQUIRE_NONNULL(jsg::JsValue(args[1]).tryCast<jsg::JsArray>(), TypeError,
          "structuredClone() expects an array of objects to transfer.");
      elements = requireElements(js, list, "structuredClone"_kj);
    }
    auto transfer = KJ_MAP(element, elements) { return jsg::JsValue(element); };
    return jsg::JsValue(args[0]).structuredClone(js, transfer);
  });
}

// performance.now() on the receiver, and the receiver check alone for the
// timeOrigin getter. V8 checks the receiver against a signature for
// Performance's template before either runs (see "THE C++ CONTRACT" in
// src/per_isolate/performance/AGENTS.md), so neither checks it again.
//
// PerformanceNow's function data is Performance's wrappable tag range, packed
// by packTagRange(), so that unwrapping the receiver costs no type lookup.
static v8::Local<v8::Value> packTagRange(jsg::Lock& js, v8::CppHeapPointerTagRange range) {
  static_assert(static_cast<uint32_t>(v8::CppHeapPointerTag::kLastTag) <= 0xffff);
  auto first = static_cast<uint32_t>(range.first);
  auto last = static_cast<uint32_t>(range.last);
  return v8::Integer::NewFromUnsigned(js.v8Isolate, first << 16 | last);
}

static v8::CppHeapPointerTagRange unpackTagRange(v8::Local<v8::Data> data) {
  uint32_t packed = data.As<v8::Value>().As<v8::Uint32>()->Value();
  return v8::CppHeapPointerTagRange(static_cast<v8::CppHeapPointerTag>(packed >> 16),
      static_cast<v8::CppHeapPointerTag>(packed & 0xffff));
}

static void PerformanceNow(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return js.num(
        api::performanceNowForBootstrap(js, args.This(), unpackTagRange(jsg::callbackData(args))));
  });
}

// TODO(soon): Temporary until the TS conversion of the types is completed.
template <typename T>
static void GlobalGetInstance(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return js.allocWrapped<T>();
  });
}

// nativeOps('globals').getGlobalNestedTypes(). JSG builds the classes of GlobalNestedTypes
// according to the compatibility flags, so this throws in the main phase of the bootstrap, as
// getCompatFlags() does.
static void GlobalGetGlobalNestedTypes(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    requirePostSnapshotPhase(js, "nativeOps('globals').getGlobalNestedTypes()"_kj);
    return js.allocWrapped<api::GlobalNestedTypes>();
  });
}

static void GlobalGetPerformance(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return js.allocWrapped<api::Performance>(Worker::Isolate::from(js).getLimitEnforcer());
  });
}

// nativeOps('globals').getBuffer(): the value of the `Buffer` global under nodejs_compat_v2, which
// is node:buffer's Buffer, or undefined without a module registry. Each call resolves the module,
// which loads it on the first. The global is a native data property (`defineNativeDataProperty()`),
// and `src/per_isolate/node-globals.ts` stores the resolved value if the original property survived
// evaluation.
static void GlobalGetBuffer(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    // A property read must not run the Worker's pending microtasks. Resolve as a nested evaluation
    // in both registries so microtasks wait for the normal checkpoint.
    jsg::Lock::ModuleEvaluationScope scope(js);
    KJ_IF_SOME(module, js.resolveModule("node:buffer"_kj)) {
      // When requireReturnsDefaultExport is enabled, resolveModule() returns the default export.
      // Otherwise it returns the module namespace.
      jsg::JsObject obj = module;
      if (module.has(js, "default"_kj)) {
        obj = JSG_REQUIRE_NONNULL(module.get(js, "default"_kj).tryCast<jsg::JsObject>(), TypeError,
            "Invalid node:buffer implementation");
      }
      auto buffer = obj.get(js, "Buffer"_kj);
      JSG_REQUIRE(buffer.isFunction(), TypeError, "Invalid node:buffer implementation");
      return buffer;
    }
    // No module registry is installed, so there is no node:buffer.
    return js.v8Undefined();
  });
}

// nativeOps('globals').getProcess(): the value of the `process` global under nodejs_compat_v2,
// which is the process object, or undefined without a module registry. Each call resolves the
// module, which loads it on the first. The global is a native data property
// (`defineNativeDataProperty()`), and `src/per_isolate/node-globals.ts` stores the resolved value
// if the original property survived evaluation.
static void GlobalGetProcess(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    // The process object's own module rather than node:process, whose named exports include the
    // stdio streams and so force them to be built. enable_nodejs_process_v2 selects which.
    kj::StringPtr specifier = FeatureFlags::get(js).getEnableNodeJsProcessV2()
        ? "node-internal:public_process"_kj
        : "node-internal:legacy_process"_kj;
    // As in GlobalGetBuffer(), a property read must not run the Worker's pending microtasks.
    jsg::Lock::ModuleEvaluationScope scope(js);
    KJ_IF_SOME(module, js.resolveInternalModule(specifier)) {
      // When requireReturnsDefaultExport is enabled, resolveInternalModule() returns the default
      // export. Otherwise it returns the module namespace.
      auto process =
          module.has(js, "default"_kj) ? module.get(js, "default"_kj) : jsg::JsValue(module);
      JSG_REQUIRE(process.isObject(), TypeError, "Invalid node:process implementation");
      return process;
    }
    // No module registry is installed, so there is no process module.
    return js.v8Undefined();
  });
}

static double PerformanceNowFastApi(
    v8::Local<v8::Object> receiver, v8::FastApiCallbackOptions& options) {
  auto isolate = options.isolate;
  v8::HandleScope handleScope(isolate);
  auto& js = jsg::Lock::from(isolate);
  // V8 16.0.51 and later expose the data as the public `data` member and deprecate `DataV2()`;
  // before that, `data` is private (or deprecated) and `DataV2()` is the accessor.
#if V8_MAJOR_VERSION > 16 ||                                                                       \
    (V8_MAJOR_VERSION == 16 && (V8_MINOR_VERSION > 0 || V8_BUILD_NUMBER >= 51))
  auto tagRange = unpackTagRange(options.data);
#else
  auto tagRange = unpackTagRange(options.DataV2());
#endif
  return jsg::liftKj<double>(
      isolate, [&] { return api::performanceNowForBootstrap(js, receiver, tagRange); });
}

static void RequirePerformance(const v8::FunctionCallbackInfo<v8::Value>&) {}

static void RequirePerformanceFastApi(v8::Local<v8::Object>, v8::FastApiCallbackOptions&) {}

static const v8::CFunction fast_performance_now_ = v8::CFunction::Make(PerformanceNowFastApi);
static const v8::CFunction fast_require_performance_ =
    v8::CFunction::Make(RequirePerformanceFastApi);

static void GetPerformancePrototype(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    return api::getPerformancePrototypeForBootstrap(js);
  });
}

static const v8::CFunction fast_mark_promise_handled_ =
    v8::CFunction::Make(MarkPromiseHandledFastApi);

#ifdef WORKERD_FUZZILLI
// Runs the command that the first argument names, with the second as its argument. FUZZILLI_CRASH
// crashes the process on purpose, to test that the fuzzer notices, so this is the one op that may.
static void RunFuzzilliCommand(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    jsg::Arguments<jsg::Value> values(kj::arr(js.v8Ref(args[0]), js.v8Ref(args[1])));
    fuzzilli_handler(js, values);
    return js.v8Undefined();
  });
}
#endif

v8::Local<v8::Value> makeMethod(jsg::Lock& js,
    v8::FunctionCallback callback,
    v8::SideEffectType sideEffect,
    const v8::CFunction* c_function = nullptr,
    v8::Local<v8::Signature> signature = {},
    v8::Local<v8::Value> data = {}) {
  jsg::isolateRegisterExternalReference(js.v8Isolate, reinterpret_cast<intptr_t>(callback));
  if (c_function != nullptr) {
    jsg::isolateRegisterExternalReference(js.v8Isolate, reinterpret_cast<intptr_t>(c_function));
  }
  return jsg::check(v8::FunctionTemplate::New(js.v8Isolate, callback, data, signature, 0,
      v8::ConstructorBehavior::kThrow, sideEffect, c_function)
                        ->GetFunction(js.v8Context()));
}

v8::Local<v8::Value> getFastMethodNoSideEffect(
    jsg::Lock& js, v8::FunctionCallback callback, const v8::CFunction* c_function) {
  return makeMethod(js, callback, v8::SideEffectType::kHasNoSideEffect, c_function);
}

v8::Local<v8::Value> getFastMethod(
    jsg::Lock& js, v8::FunctionCallback callback, const v8::CFunction* c_function) {
  return makeMethod(js, callback, v8::SideEffectType::kHasSideEffect, c_function);
}

// A fast method that V8 calls only with a `this` built from `receiverTemplate`
// (or a subclass of it), throwing "Illegal invocation" for any other receiver.
v8::Local<v8::Value> getFastReceiverMethod(jsg::Lock& js,
    v8::FunctionCallback callback,
    const v8::CFunction* c_function,
    v8::Local<v8::FunctionTemplate> receiverTemplate,
    v8::Local<v8::Value> data = {}) {
  return makeMethod(js, callback, v8::SideEffectType::kHasSideEffect, c_function,
      v8::Signature::New(js.v8Isolate, receiverTemplate), data);
}

v8::Local<v8::Value> getMethod(jsg::Lock& js, v8::FunctionCallback callback) {
  return makeMethod(js, callback, v8::SideEffectType::kHasSideEffect);
}

void setOp(jsg::Lock& js, jsg::JsObject ops, kj::StringPtr name, v8::Local<v8::Value> value) {
  ops.set(js, name, jsg::JsValue(value));
}

// nativeOps('abort'): abort-bootstrap.h.
void initializeAbort(jsg::Lock& js, jsg::JsObject ops) {
  setNativeOp(js, ops, "addAbortAlgorithm"_kj, AddAbortAlgorithm);
  setNativeOp(js, ops, "getAborted"_kj, GetAborted);
  setNativeOp(js, ops, "signalAbort"_kj, SignalAbort);
  api::initializeTypeScriptAbortOps(js, ops);
}

// nativeOps('compression'): compression.h.
void initializeCompression(jsg::Lock& js, jsg::JsObject ops) {
  setNativeOp(js, ops, "newCompressionCodec"_kj, api::newCompressionCodecCallback);
}

// nativeOps('digest'): crypto/digest-bootstrap.h.
void initializeDigest(jsg::Lock& js, jsg::JsObject ops) {
  setNativeOp(js, ops, "createDigestContext"_kj, CreateDigestContext);
}

// nativeOps('encoding'): UTF-8 and base64.
void initializeEncoding(jsg::Lock& js, jsg::JsObject ops) {
  setNativeOp(js, ops, "utf8Length"_kj, Utf8Length);
  setNativeOp(js, ops, "base64"_kj, Base64);
  setOp(js, ops, "TextDecoderUtil"_kj,
      util::Autogate::isEnabled(util::AutogateKey::TS_TEXT_DECODER)
          ? v8::Local<v8::Value>(api::getTextDecoderUtil(js))
          : js.v8Undefined());
  setOp(js, ops, "TextEncoderUtil"_kj, v8::Local<v8::Value>(api::getTextEncoderUtil(js)));
}

// nativeOps('entrypoints'): entrypoints-bootstrap.h.
void initializeEntrypoints(jsg::Lock& js, jsg::JsObject ops) {
  setNativeOp(js, ops, "isDurableObjectState"_kj, IsDurableObjectState);
  setNativeOp(js, ops, "isExecutionContext"_kj, IsExecutionContext);
}

// nativeOps('events'): event-target-bootstrap.h.
void initializeEvents(jsg::Lock& js, jsg::JsObject ops) {
  setNativeOp(js, ops, "setListenerCountHook"_kj, SetListenerCountHook);
  setNativeOp(js, ops, "getEventHandlerAttribute"_kj, GetEventHandlerAttribute);
  setNativeOp(js, ops, "setEventHandlerAttribute"_kj, SetEventHandlerAttribute);
  setNativeOp(js, ops, "dispatchEvent"_kj, DispatchEvent);
  setNativeOp(js, ops, "createTrustedEvent"_kj, CreateTrustedEvent);
  setNativeOp(js, ops, "createTrustedMessageEvent"_kj, CreateTrustedMessageEvent);
  setNativeOp(js, ops, "createTrustedOpenEvent"_kj, CreateTrustedOpenEvent);
  setNativeOp(js, ops, "createTrustedErrorEvent"_kj, CreateTrustedErrorEvent);
  setNativeOp(js, ops, "reportListenerError"_kj, ReportListenerError);
  setNativeOp(js, ops, "describeNativeTarget"_kj, DescribeNativeTarget);
  setNativeOp(js, ops, "nativeListenerCountChanged"_kj, NativeListenerCountChanged);
  setNativeOp(js, ops, "rejectionListenerCountChanged"_kj, RejectionListenerCountChanged);
  setNativeOp(js, ops, "describeNativeEvent"_kj, DescribeNativeEvent);
  setNativeOp(js, ops, "getNativeConstructors"_kj, GetNativeConstructors);
}

// nativeOps('filesystem'): filesystem-bootstrap.h.
void initializeFilesystem(jsg::Lock& js, jsg::JsObject ops) {
  setNativeOp(js, ops, "createFileSystemWriteContext"_kj, CreateFileSystemWriteContext);
}

// nativeOps('fuzzilli'): fuzzilli.h. Empty unless built with WORKERD_FUZZILLI, so a script checks
// that the op exists.
void initializeFuzzilli(jsg::Lock& js, jsg::JsObject ops) {
#ifdef WORKERD_FUZZILLI
  setNativeOp(js, ops, "fuzzilli"_kj, RunFuzzilliCommand);
#endif
}

// nativeOps('io'): request-io.h, and recognizing a service binding to fetch through one.
void initializeIo(jsg::Lock& js, jsg::JsObject ops) {
  setNativeOp(js, ops, "createRequestIo"_kj, CreateRequestIo);
  setNativeOp(js, ops, "isFetcher"_kj, IsFetcher);
}

// nativeOps('mime'): MIME type parsing and serialization.
void initializeMime(jsg::Lock& js, jsg::JsObject ops) {
  setNativeOp(js, ops, "mimeTypeParse"_kj, MimeTypeParse);
  setNativeOp(js, ops, "mimeTypeSerialize"_kj, MimeTypeSerialize);
}

// nativeOps('navigator'): navigator-bootstrap.h.
void initializeNavigator(jsg::Lock& js, jsg::JsObject ops) {
  setNativeOp(js, ops, "createNavigatorNative"_kj, CreateNavigatorNative);
}

// nativeOps('performance'): performance-bootstrap.h.
void initializePerformance(jsg::Lock& js, jsg::JsObject ops) {
  auto performanceTemplate = api::getPerformanceTemplateForBootstrap(js);
  setOp(js, ops, "performanceNow"_kj,
      getFastReceiverMethod(js, PerformanceNow, &fast_performance_now_, performanceTemplate,
          packTagRange(js, api::getPerformanceTagRangeForBootstrap(js))));
  setOp(js, ops, "requirePerformance"_kj,
      getFastReceiverMethod(
          js, RequirePerformance, &fast_require_performance_, performanceTemplate));
  setNativeOp(js, ops, "getPerformancePrototype"_kj, GetPerformancePrototype);
}

// nativeOps('scheduler'): scheduler-bootstrap.h.
void initializeScheduler(jsg::Lock& js, jsg::JsObject ops) {
  setNativeOp(js, ops, "wait"_kj, SchedulerWait);
}

// nativeOps('serialization'): structured cloning (jsg/ser.h).
void initializeSerialization(jsg::Lock& js, jsg::JsObject ops) {
  setNativeOp(js, ops, "cloneMessageData"_kj, CloneMessageData);
  setNativeOp(js, ops, "structuredClone"_kj, StructuredClone);
}

// nativeOps('streams'): what the bootstrap needs to know of either streams implementation.
void initializeStreams(jsg::Lock& js, jsg::JsObject ops) {
  setNativeOp(js, ops, "readableStreamState"_kj, ReadableStreamState);
  setNativeOp(js, ops, "tunnelStreamReason"_kj, TunnelStreamReason);
}

// nativeOps('timers'): the timer globals, which schedule through ServiceWorkerGlobalScope.
void initializeTimers(jsg::Lock& js, jsg::JsObject ops) {
  setNativeOp(js, ops, "setTimeout"_kj, SetTimeout);
  setNativeOp(js, ops, "setInterval"_kj, SetInterval);
  setNativeOp(js, ops, "clearTimer"_kj, ClearTimer);
  setNativeOp(js, ops, "setImmediate"_kj, SetImmediate);
  setNativeOp(js, ops, "clearImmediate"_kj, ClearImmediate);
  setNativeOp(js, ops, "queueMicrotask"_kj, QueueMicrotask);
}

// nativeOps('types'): V8's checks of a value's type, as fast API calls.
void initializeTypes(jsg::Lock& js, jsg::JsObject ops) {
#define V(Name)                                                                                    \
  setOp(js, ops, "is" #Name, getFastMethodNoSideEffect(js, Is##Name, &fast_is_##Name##_));
  VALUE_METHOD_MAP(V)
#undef V
  setOp(js, ops, "isAnyArrayBuffer"_kj,
      getFastMethodNoSideEffect(js, IsAnyArrayBuffer, &fast_is_any_array_buffer_));
}

// nativeOps('url'): url-bootstrap.h, and parsing an absolute URL.
void initializeUrl(jsg::Lock& js, jsg::JsObject ops) {
  setNativeOp(js, ops, "parseUrl"_kj, ParseUrl);
  setNativeOp(js, ops, "urlParse"_kj, UrlParse);
  setNativeOp(js, ops, "urlCanParse"_kj, UrlCanParse);
  setNativeOp(js, ops, "urlUpdate"_kj, UrlUpdate);
  setNativeOp(js, ops, "urlOrigin"_kj, UrlOrigin);
  setNativeOp(js, ops, "createLegacyUrl"_kj, CreateLegacyUrl);
  setNativeOp(js, ops, "tryCreateLegacyUrl"_kj, TryCreateLegacyUrl);
  setNativeOp(js, ops, "createLegacySearchParams"_kj, CreateLegacySearchParams);
}

// nativeOps('urlpattern'): urlpattern-bootstrap.h.
void initializeUrlPattern(jsg::Lock& js, jsg::JsObject ops) {
  setNativeOp(js, ops, "urlPatternCompile"_kj, UrlPatternCompile);
  setNativeOp(js, ops, "urlPatternProcessInit"_kj, UrlPatternProcessInit);
  setNativeOp(js, ops, "legacyUrlPatternCompile"_kj, LegacyUrlPatternCompile);
  setNativeOp(js, ops, "legacyUrlPatternProcessInit"_kj, LegacyUrlPatternProcessInit);
}

// nativeOps('warnings'): warnings about the Worker's code.
void initializeWarnings(jsg::Lock& js, jsg::JsObject ops) {
  setNativeOp(js, ops, "logWarningOnce"_kj, LogWarningOnce);
  setNativeOp(js, ops, "logWarning"_kj, LogWarning);
}

// nativeOps('util'): V8 primitives with no JavaScript counterpart.
void initializeUtil(jsg::Lock& js, jsg::JsObject ops) {
  setOp(js, ops, "markPromiseHandled"_kj,
      getFastMethod(js, MarkPromiseHandled, &fast_mark_promise_handled_));
  setNativeOp(js, ops, "getApiSymbol"_kj, GetApiSymbol);
  setNativeOp(js, ops, "getPrivateSymbol"_kj, GetPrivateSymbol);
  setNativeOp(js, ops, "newPrivateSymbol"_kj, NewPrivateSymbol);
  setNativeOp(js, ops, "queueReaction"_kj, QueueReaction);
  setNativeOp(js, ops, "reportError"_kj, ReportError);
}

// nativeOps('globals'): methods supporting access to internally
// implemented globals
void initializeGlobals(jsg::Lock& js, jsg::JsObject ops) {
  // TODO(soon): Remove these once these are migrated to TS
  setNativeOp(js, ops, "getCrypto"_kj, GlobalGetInstance<api::Crypto>);
  setNativeOp(js, ops, "getCaches"_kj, GlobalGetInstance<api::CacheStorage>);
  setNativeOp(js, ops, "getScheduler"_kj, GlobalGetInstance<api::Scheduler>);
  setNativeOp(js, ops, "getCloudflare"_kj, GlobalGetInstance<api::Cloudflare>);
  setNativeOp(js, ops, "getNavigator"_kj, GlobalGetInstance<api::Navigator>);
  setNativeOp(js, ops, "getPerformance"_kj, GlobalGetPerformance);
  setNativeOp(js, ops, "getBuffer"_kj, GlobalGetBuffer);
  setNativeOp(js, ops, "getProcess"_kj, GlobalGetProcess);
  setNativeOp(js, ops, "getGlobalNestedTypes"_kj, GlobalGetGlobalNestedTypes);
}

constexpr NativeOps NATIVE_OPS[] = {
  {"abort"_kj, &initializeAbort},
  {"compression"_kj, &initializeCompression},
  {"digest"_kj, &initializeDigest},
  {"encoding"_kj, &initializeEncoding},
  {"entrypoints"_kj, &initializeEntrypoints},
  {"events"_kj, &initializeEvents},
  {"filesystem"_kj, &initializeFilesystem},
  {"fuzzilli"_kj, &initializeFuzzilli},
  {"globals"_kj, &initializeGlobals},
  {"io"_kj, &initializeIo},
  {"mime"_kj, &initializeMime},
  {"navigator"_kj, &initializeNavigator},
  {"performance"_kj, &initializePerformance},
  {"scheduler"_kj, &initializeScheduler},
  {"serialization"_kj, &initializeSerialization},
  {"streams"_kj, &initializeStreams},
  {"timers"_kj, &initializeTimers},
  {"types"_kj, &initializeTypes},
  {"url"_kj, &initializeUrl},
  {"urlpattern"_kj, &initializeUrlPattern},
  {"util"_kj, &initializeUtil},
  {"warnings"_kj, &initializeWarnings},
};

}  // namespace

kj::ArrayPtr<const NativeOps> getPerIsolateNativeOps() {
  return NATIVE_OPS;
}

void setNativeOp(
    jsg::Lock& js, jsg::JsObject ops, kj::StringPtr name, v8::FunctionCallback callback) {
  setOp(js, ops, name, getMethod(js, callback));
}

void setNativeOp(jsg::Lock& js,
    jsg::JsObject ops,
    kj::StringPtr name,
    v8::FunctionCallback callback,
    jsg::JsValue data) {
  setOp(js, ops, name,
      makeMethod(js, callback, v8::SideEffectType::kHasSideEffect, nullptr, {}, data));
}

}  // namespace workerd
