// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "per-isolate-native-ops.h"

#include <workerd/api/abort-bootstrap.h>
#include <workerd/api/bootstrap-utils.h>
#include <workerd/api/compression.h>
#include <workerd/api/crypto/digest-bootstrap.h>
#include <workerd/api/encoding.h>
#include <workerd/api/event-target-bootstrap.h>
#include <workerd/api/filesystem-bootstrap.h>
#include <workerd/api/navigator-bootstrap.h>
#include <workerd/api/performance-bootstrap.h>
#include <workerd/api/request-io.h>
#include <workerd/api/url-bootstrap.h>
#include <workerd/api/urlpattern-bootstrap.h>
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

// Structured-clones a MessagePort message as postMessage() does: serializes it (which can throw
// a DataCloneError, and runs any getters on it), rejects a SharedArrayBuffer anywhere in it, and
// returns the deserialized copy.
static void CloneMessageData(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    jsg::Serializer ser(js);
    ser.write(js, jsg::JsValue(args[0]));
    auto released = ser.release();
    JSG_REQUIRE(released.sharedArrayBuffers.size() == 0, TypeError,
        "SharedArrayBuffer is unsupported with MessagePort");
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

// TextEncoder.encode() for the TypeScript TextEncoderStream: see api::encodeUtf8Chunk.
static void EncodeUtf8(const v8::FunctionCallbackInfo<v8::Value>& args) {
  jsg::liftKj(args, [&]() -> v8::Local<v8::Value> {
    auto& js = jsg::Lock::from(args.GetIsolate());
    auto str = JSG_REQUIRE_NONNULL(
        jsg::JsValue(args[0]).tryCast<jsg::JsString>(), TypeError, "encodeUtf8() expects a string");
    return api::encodeUtf8Chunk(js, str);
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
  setNativeOp(js, ops, "encodeUtf8"_kj, EncodeUtf8);
  setNativeOp(js, ops, "base64"_kj, Base64);
  setOp(js, ops, "TextDecoderUtil"_kj,
      util::Autogate::isEnabled(util::AutogateKey::TS_TEXT_DECODER)
          ? v8::Local<v8::Value>(api::getTextDecoderUtil(js))
          : js.v8Undefined());
  setOp(js, ops, "TextEncoderUtil"_kj,
      util::Autogate::isEnabled(util::AutogateKey::TS_TEXT_ENCODER)
          ? v8::Local<v8::Value>(api::getTextEncoderUtil(js))
          : js.v8Undefined());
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
}

// nativeOps('filesystem'): filesystem-bootstrap.h.
void initializeFilesystem(jsg::Lock& js, jsg::JsObject ops) {
  setNativeOp(js, ops, "createFileSystemWriteContext"_kj, CreateFileSystemWriteContext);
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

// nativeOps('serialization'): structured cloning (jsg/ser.h).
void initializeSerialization(jsg::Lock& js, jsg::JsObject ops) {
  setNativeOp(js, ops, "cloneMessageData"_kj, CloneMessageData);
  setNativeOp(js, ops, "structuredClone"_kj, StructuredClone);
}

// nativeOps('streams'): what the bootstrap needs to know of either streams implementation.
void initializeStreams(jsg::Lock& js, jsg::JsObject ops) {
  setNativeOp(js, ops, "readableStreamState"_kj, ReadableStreamState);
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

// nativeOps('warnings'): warnings about the Worker's code, logged once each.
void initializeWarnings(jsg::Lock& js, jsg::JsObject ops) {
  setNativeOp(js, ops, "logWarningOnce"_kj, LogWarningOnce);
}

// nativeOps('util'): V8 primitives with no JavaScript counterpart.
void initializeUtil(jsg::Lock& js, jsg::JsObject ops) {
  setOp(js, ops, "markPromiseHandled"_kj,
      getFastMethod(js, MarkPromiseHandled, &fast_mark_promise_handled_));
  setNativeOp(js, ops, "getApiSymbol"_kj, GetApiSymbol);
  setNativeOp(js, ops, "getPrivateSymbol"_kj, GetPrivateSymbol);
  setNativeOp(js, ops, "queueReaction"_kj, QueueReaction);
}

constexpr NativeOps NATIVE_OPS[] = {
  {"abort"_kj, &initializeAbort},
  {"compression"_kj, &initializeCompression},
  {"digest"_kj, &initializeDigest},
  {"encoding"_kj, &initializeEncoding},
  {"events"_kj, &initializeEvents},
  {"filesystem"_kj, &initializeFilesystem},
  {"io"_kj, &initializeIo},
  {"mime"_kj, &initializeMime},
  {"navigator"_kj, &initializeNavigator},
  {"performance"_kj, &initializePerformance},
  {"serialization"_kj, &initializeSerialization},
  {"streams"_kj, &initializeStreams},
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

}  // namespace workerd
