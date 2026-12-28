// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once
// INTERNAL IMPLEMENTATION FILE
//
// This file contains misc utility functions used elsewhere.
#include <workerd/jsg/exception.h>
#include <workerd/jsg/observer.h>

#include <v8-array-buffer.h>
#include <v8-exception.h>
#include <v8-local-handle.h>
#include <v8-object.h>
#include <v8-primitive.h>
#include <v8-promise.h>
#include <v8-version.h>

#include <kj/debug.h>
#include <kj/exception.h>
#include <kj/one-of.h>
#include <kj/refcount.h>
#include <kj/string.h>

#include <typeinfo>

#ifdef __clang__
// Marks a function that can run JavaScript, or force a GC, before it returns. JavaScript run in the
// middle of a C++ method can free the state the method borrowed, so the jsg-js-reentry clang-tidy
// check reports borrows used after a call to a marked function. The check also treats any function
// that takes a jsg::Lock&, V8's script entry points, and functions whose body in the same
// translation unit calls one of those as running JavaScript, so this is needed only where none of
// that is visible: type-erased calls, and functions that find the lock themselves.
#define JSG_MAY_RUN_JS __attribute__((annotate("jsg_may_run_js")))
// Marks a function that takes a jsg::Lock& but never runs JavaScript or forces a GC, such as an
// accessor for a handle. The jsg-js-reentry check does not count calls to it, or to its overrides.
#define JSG_NO_JS __attribute__((annotate("jsg_no_js")))
#else
#define JSG_MAY_RUN_JS
#define JSG_NO_JS
#endif

namespace v8 {
class Isolate;
}
namespace workerd::jsg {

class Lock;
class JsObject;

using uint = unsigned int;

#define JS_ERROR_TYPES(V)                                                                          \
  V("Error", Error)                                                                                \
  V("RangeError", RangeError)                                                                      \
  V("TypeError", TypeError)                                                                        \
  V("SyntaxError", SyntaxError)                                                                    \
  V("ReferenceError", ReferenceError)                                                              \
  V("CompileError", WasmCompileError)                                                              \
  V("LinkError", WasmLinkError)                                                                    \
  V("RuntimeError", WasmRuntimeError)                                                              \
  V("SuspendError", WasmSuspendError)                                                              \
  V("AggregateError", AggregateError)                                                              \
  V("SuppressedError", SuppressedError)                                                            \
  V("URIError", URIError)                                                                          \
  V("EvalError", EvalError)

// When a C++ callback wishes to throw a JavaScript exception, it should first call
// isolate->ThrowException() to set the JavaScript error value, then it should throw
// JsExceptionThrown() as a C++ exception. This will be caught by the callback glue before the
// code returns to V8.
//
// This differs from the usual convention in V8 which is to return a v8::Maybe that is null in the
// case an exception is thrown. Writing code that deals with maybes is cumbersome and error-prone
// compared to C++ exceptions.
class JsExceptionThrown: public std::exception {
 public:
  JsExceptionThrown();
  ~JsExceptionThrown() noexcept = default;  // We must match `std::exception`'s noexcept.
  const char* what() const noexcept override;

 private:
  void* trace[16];
  kj::ArrayPtr<void* const> tracePtr;
  mutable kj::String whatBuffer;
};

bool getCaptureThrowsAsRejections(v8::Isolate* isolate);
// jsg::Lock::isEvalAllowed() and setAllowEval(), for the Rust JSG shims, which have the isolate
// but not its jsg::Lock.
bool isEvalAllowed(v8::Isolate* isolate);
void setAllowEval(v8::Isolate* isolate, bool allow);
bool getShouldSetToStringTag(v8::Isolate* isolate);
bool getShouldSetImmutablePrototype(v8::Isolate* isolate);
bool getSpecCompliantPropertyAttributes(v8::Isolate* isolate);

kj::String fullyQualifiedTypeName(const std::type_info& type);
kj::String typeName(const std::type_info& type);

// Converts Latin-1 to UTF-8. Copies its input before it measures it, so `latin1` may be memory that
// another thread can write, such as memory in the V8 sandbox.
kj::String latin1ToUtf8(kj::ArrayPtr<const char> latin1);
// The same without the copy, and returns `latin1` itself if it is ASCII. The bytes must be outside
// the V8 sandbox, and nothing else may write them during the call: a buffer sized by measuring them
// is overrun if they change before they are converted. A kj::String can wrap memory that isn't its
// own, so use the overload above for one that may.
kj::String latin1ToUtf8(kj::String latin1);

// Creates a JavaScript error that obfuscates the exception details, while logging the full details
// to stderr. If the KJ exception was created using throwTunneledException(), don't log anything
// but instead return the original reconstructed JavaScript exception.
v8::Local<v8::Value> makeInternalError(v8::Isolate* isolate, kj::StringPtr internalMessage);

// Creates a JavaScript error that obfuscates the exception details, while logging the full details
// to stderr. If the KJ exception was created using throwTunneledException(), don't log anything
// but instead return the original reconstructed JavaScript exception.
v8::Local<v8::Value> exceptionToJs(
    v8::Isolate* isolate, kj::Exception&& exception, ExceptionToJsOptions options = {});

// The `name`, `message` and `stack` properties of the JavaScript error that a kj::Exception
// converts to.
struct JsErrorDescription {
  kj::String name;
  kj::String message;

  // The `stack` property, which normally begins by repeating the name and the message. None if
  // the error has no stack trace beyond that.
  kj::Maybe<kj::String> stack;

  // Set if the exception is internal, meaning its details are hidden from JavaScript: what
  // InternalExceptionObserver::reportInternalException() is told about it.
  kj::Maybe<InternalExceptionObserver::Detail> internalException;

  // The internal error id that `message` refers to, if it refers to one. `internalException` has
  // the id only if the exception was logged under it.
  kj::Maybe<InternalExceptionObserver::Detail::InternalErrorId> internalErrorId;
};

// Describes the JavaScript error that exceptionToJs() converts `exception` to when
// `options.trusted` is set, without creating it. This needs neither the isolate lock nor V8, so
// it can be called while another thread runs JavaScript in the isolate.
//
// Like exceptionToJs(), this logs the full details of an internal exception to stderr, under the
// id that `message` refers to, and reports the exception to `observer`. Pass the observer of the
// isolate that the exception is described for, which exceptionToJs() would report it to. To
// convert the exception afterwards without logging and reporting it a second time, pass the
// description as ExceptionToJsOptions::alreadyDescribed.
//
// A tunneled JavaScript error is described from the JsExceptionMetadata recorded when it was
// tunneled, which holds at most 4KB of each property. A stack that is cut off before its first
// frame is left out.
JsErrorDescription describeAsJsError(
    const kj::Exception& exception, kj::Maybe<const InternalExceptionObserver&> observer);

// calls makeInternalError() and then tells the isolate to throw it.
void throwInternalError(v8::Isolate* isolate, kj::StringPtr internalMessage);

// calls makeInternalError() and then tells the isolate to throw it.
void throwInternalError(
    v8::Isolate* isolate, kj::Exception&& exception, ExceptionToJsOptions options = {});

constexpr kj::Exception::DetailTypeId TUNNELED_EXCEPTION_DETAIL_ID = 0xe8027292171b1646ull;

// Marker detail present when the TUNNELED_EXCEPTION_DETAIL_ID payload was written with enhanced
// error serialization. Only that format lets the reader drop the stacks of the errors it contains,
// so untrusted readers ignore a payload without this marker. Its value is a single byte, not
// empty, so that runtimes whose Rust bridge cannot copy an empty detail can still read it.
constexpr kj::Exception::DetailTypeId TUNNELED_EXCEPTION_ENHANCED_DETAIL_ID = 0xbdc917cdea1f7681ull;

// Detail type for JavaScript exception metadata (error type, message and stack trace)
constexpr kj::Exception::DetailTypeId JS_EXCEPTION_METADATA_DETAIL_ID = 0xa9ae63464030fcefull;

// The version of V8's serialization format in which addExceptionDetail() writes the value of a
// tunneled exception. It is fixed so that we don't break compatibility if V8 introduces a new
// version. It can be bumped to match the new version once all of production is updated to
// understand it.
constexpr uint32_t TUNNELED_EXCEPTION_SERIALIZATION_VERSION = 15;

// The longest error type, stack trace or message that addJsExceptionMetadata() keeps, in bytes.
constexpr size_t JS_EXCEPTION_METADATA_MAX_FIELD_SIZE = 4096;

// Whether `description`, an object's description by toDetailString() (jsg.h), starts with the
// name of an error type whose description createTunneledException() keeps as it is, after "jsg."
// (JS_ERROR_TYPES and DOMException). The description of any other value follows "jsg.Error: ".
bool startsWithTunneledErrorType(kj::ArrayPtr<const char> description);

// Detail type for Durable Object metadata on exceptions propagated out of actor execution.
constexpr kj::Exception::DetailTypeId DURABLE_OBJECT_EXCEPTION_METADATA_DETAIL_ID =
    0xb6e3c4156a4f9d22ull;

// Add a serialized copy of the exception value to the KJ exception, as a "detail".
void addExceptionDetail(Lock& js, kj::Exception& exception, v8::Local<v8::Value> handle);

// Extract and add JavaScript exception metadata (error type, message and stack trace) to the KJ
// exception. Serializes using Cap'n Proto schema defined in exception-metadata.capnp.
//
// describeAsJsError() describes a tunneled error from this metadata, so an exception that gets the
// serialized copy above must get the metadata too.
void addJsExceptionMetadata(Lock& js, kj::Exception& exception, v8::Local<v8::Value> handle);

// Attach the Durable Object id that produced an exception before it is propagated over RPC.
void addDurableObjectId(kj::Exception& exception, kj::StringPtr durableObjectId);

// addDurableObjectId() with `durableObjectId`, if any, unless `exception` is a failure of the
// Durable Object's broken input gate (isExceptionFromInputGateBroken()).
void maybeAddDurableObjectId(kj::Exception& exception, kj::Maybe<kj::StringPtr> durableObjectId);

// Read Durable Object id metadata attached by addDurableObjectId(), if present.
kj::Maybe<kj::String> getDurableObjectId(const kj::Exception& exception);

struct TypeErrorContext {
  enum Kind : uint8_t {
    METHOD_ARGUMENT,       // has type name, member (method) name, and argument index
    CONSTRUCTOR_ARGUMENT,  // has type name, argument index
    SETTER_ARGUMENT,       // has type name and member (property) name
    STRUCT_FIELD,          // has type name and member (field) name
    ARRAY_ELEMENT,         // has argument (element) index
                           // TODO(someday): Capture where the array itself was declared?
    CALLBACK_ARGUMENT,     // has argument index
                           // TODO(someday): Track where callback was introduced for better errors.
    CALLBACK_RETURN,       // has nothing
                           // TODO(someday): Track where callback was introduced for better errors.
    DICT_KEY,              // has member (key) name
    DICT_FIELD,            // has member (field) name
    PROMISE_RESOLUTION,    // has nothing
                           // TODO(someday): Track where the promise was introduced.
    OTHER,                 // has nothing
  };

  Kind kind;
  uint argumentIndex;
  kj::Maybe<const std::type_info&> type;
  const char* memberName;

  static inline TypeErrorContext methodArgument(
      const std::type_info& type, const char* methodName, uint argumentIndex) {
    return {METHOD_ARGUMENT, argumentIndex, type, methodName};
  }
  static inline TypeErrorContext constructorArgument(
      const std::type_info& type, uint argumentIndex) {
    return {CONSTRUCTOR_ARGUMENT, argumentIndex, type, nullptr};
  }
  static inline TypeErrorContext setterArgument(
      const std::type_info& type, const char* propertyName) {
    return {SETTER_ARGUMENT, 0, type, propertyName};
  }
  static inline TypeErrorContext structField(const std::type_info& type, const char* fieldName) {
    return {STRUCT_FIELD, 0, type, fieldName};
  }
  static inline TypeErrorContext arrayElement(uint index) {
    return {ARRAY_ELEMENT, index, kj::none, nullptr};
  }
  static inline TypeErrorContext callbackArgument(uint argumentIndex) {
    return {CALLBACK_ARGUMENT, argumentIndex, kj::none, nullptr};
  }
  static inline TypeErrorContext callbackReturn() {
    return {CALLBACK_RETURN, 0, kj::none, nullptr};
  }
  static inline TypeErrorContext dictKey(const char* keyName) {
    return {DICT_KEY, 0, kj::none, keyName};
  }
  static inline TypeErrorContext dictField(const char* fieldName) {
    return {DICT_FIELD, 0, kj::none, fieldName};
  }
  static inline TypeErrorContext promiseResolution() {
    return {PROMISE_RESOLUTION, 0, kj::none, nullptr};
  }
  static inline TypeErrorContext other() {
    return {OTHER, 0, kj::none, nullptr};
  }
};

// Throw a JavaScript exception indicating an argument type error, and then throw a C++ exception
// of type JsExceptionThrown, which will be caught by liftKj().
[[noreturn]] void throwTypeError(
    v8::Isolate* isolate, TypeErrorContext errorContext, const char* expectedType);

// Throw a JavaScript exception indicating an argument type error, and then throw a C++ exception
// of type JsExceptionThrown, which will be caught by liftKj().
[[noreturn]] void throwTypeError(
    v8::Isolate* isolate, TypeErrorContext errorContext, const std::type_info& expectedType);

// Throw a JavaScript exception indicating an argument type error, and then throw a C++ exception
// of type JsExceptionThrown, which will be caught by liftKj().
[[noreturn]] void throwTypeError(
    v8::Isolate* isolate, TypeErrorContext errorContext, kj::String expectedType);

// Throw a JavaScript TypeError with a free-form message.
[[noreturn]] void throwTypeError(v8::Isolate* isolate, kj::StringPtr message);

// Callback used when attempting to construct a type that can't be constructed from JavaScript.
void throwIllegalConstructor(const v8::FunctionCallbackInfo<v8::Value>& args);

kj::StringPtr extractTunneledExceptionDescription(kj::StringPtr message);

// Given a JavaScript exception, returns a KJ exception that contains a tunneled exception type that
// can be converted back to JavaScript via makeInternalError().
kj::Exception createTunneledException(v8::Isolate* isolate, v8::Local<v8::Value> exception);

// Given a JavaScript exception, throw a KJ exception that contains a tunneled exception type that
// can be converted back to JavaScript via makeInternalError().
//
// Equivalent to throwing the exception returned by `createTunneledException(exception)`.
[[noreturn]] void throwTunneledException(v8::Isolate* isolate, v8::Local<v8::Value> exception);

template <typename T>
v8::Local<T> check(v8::MaybeLocal<T> maybe) {
  // V8 usually returns a MaybeLocal to mean that the function can throw a JavaScript exception.
  // If the MaybeLocal is empty then an exception was already thrown.

  v8::Local<T> result;
  if (!maybe.ToLocal(&result)) {
    throw JsExceptionThrown();
  }
  return result;
}

template <typename T>
T check(v8::Maybe<T> maybe) {
  T result;
  if (maybe.To(&result)) {
    return result;
  } else {
    throw JsExceptionThrown();
  }
}

// Reads a property as `check(object->Get(context, name))` does, but skips most of the work when
// `name` is a symbol or internalized and the object and its prototypes are ordinary ones with data
// properties. Use it where C++ reads many properties of one object, most of which are absent.
//
// TryGetOrdinaryProperty() is not upstream V8: it comes from
// patches/v8/2026-12-25-Add-v8-Object-TryGetOrdinaryProperty.patch.
JSG_MAY_RUN_JS inline v8::Local<v8::Value> getProperty(v8::Isolate* isolate,
    v8::Local<v8::Context> context,
    v8::Local<v8::Object> object,
    v8::Local<v8::Name> name) {
  v8::Local<v8::Value> value;
  if (object->TryGetOrdinaryProperty(isolate, name).ToLocal(&value)) return value;
  return check(object->Get(context, name));
}

// View the contents of the given v8::ArrayBuffer/ArrayBufferView as an ArrayPtr<byte>.
kj::Array<kj::byte> asBytes(v8::Local<v8::ArrayBuffer> arrayBuffer);

// View the contents of the given v8::ArrayBuffer/ArrayBufferView as an ArrayPtr<byte>.
kj::Array<kj::byte> asBytes(v8::Local<v8::ArrayBufferView> arrayBufferView);

// View the contents of the given v8::SharedArrayBuffer as an ArrayPtr<byte>.
kj::Array<kj::byte> asBytes(v8::Local<v8::SharedArrayBuffer> sharedArrayBuffer);

// Freeze the given object and all its members, making it recursively immutable.
//
// WARNING: This function is unsafe to call on user-provided content since if the value is cyclic
//   or may contain non-simple values it won't do the right thing. It is safe to call this on the
//   output of JSON.parse().
// TODO(cleanup): Maybe replace this with a function that parses and freezes JSON in one step.
void recursivelyFreeze(v8::Local<v8::Context> context, v8::Local<v8::Value> value);

// Make a deep clone of the given object.
v8::Local<v8::Value> deepClone(v8::Local<v8::Context> context, v8::Local<v8::Value> value);

// Make a JavaScript String in v8's Heap.
//
// The type T of kj::Array<T> will determine the specific type of v8 string that is created:
// * When T is const char, the kj::Array<T> is interpreted as UTF-8.
// * When T is char16_t, the kj::Array<T> is interpreted as UTF-16.
//
// TODO(cleanup): Call sites should migrate to the new js.str(...) variants on jsg::Lock
// rather than calling v8Str directly. Once the migration is a big further along, v8Str
// and its variants will be explicitly marked deprecated.
template <typename T>
v8::Local<v8::String> v8Str(v8::Isolate* isolate,
    kj::ArrayPtr<T> ptr,
    v8::NewStringType newType = v8::NewStringType::kNormal) {
  // The V8 string creation APIs take int for the length parameter. Guard against
  // size_t values that would overflow int and be misinterpreted (negative values
  // cause V8 to fall back to strlen, leading to heap-buffer-overflow reads).
  KJ_REQUIRE(ptr.size() <= v8::String::kMaxLength, "String is too long for a V8 string");
  if constexpr (kj::isSameType<char16_t, T>()) {
    return check(v8::String::NewFromTwoByte(
        isolate, reinterpret_cast<uint16_t*>(ptr.begin()), newType, ptr.size()));
  } else if constexpr (kj::isSameType<const char16_t, T>()) {
    return check(v8::String::NewFromTwoByte(
        isolate, reinterpret_cast<const uint16_t*>(ptr.begin()), newType, ptr.size()));
  } else if constexpr (kj::isSameType<uint16_t, T>()) {
    return check(v8::String::NewFromTwoByte(isolate, ptr.begin(), newType, ptr.size()));
  } else if constexpr (kj::isSameType<const char, T>()) {
    return check(v8::String::NewFromUtf8(isolate, ptr.begin(), newType, ptr.size()));
  } else if constexpr (kj::isSameType<char, T>()) {
    return check(v8::String::NewFromUtf8(isolate, ptr.begin(), newType, ptr.size()));
  } else {
    KJ_UNREACHABLE;
  }
}

// Make a JavaScript String in v8's Heap with the kj::StringPtr interpreted as UTF-8.
inline v8::Local<v8::String> v8Str(v8::Isolate* isolate,
    kj::StringPtr str,
    v8::NewStringType newType = v8::NewStringType::kNormal) {
  return v8Str(isolate, str.asArray(), newType);
}

inline v8::Local<v8::String> v8StrIntern(v8::Isolate* isolate, kj::StringPtr str) {
  return v8Str(isolate, str, v8::NewStringType::kInternalized);
}

template <typename T>
constexpr bool isVoid() {
  return false;
}
template <>
constexpr bool isVoid<void>() {
  return true;
}

template <typename T>
struct RemoveMaybe_;
template <typename T>
struct RemoveMaybe_<kj::Maybe<T>> {
  using Type = T;
};
template <typename T>
using RemoveMaybe = RemoveMaybe_<T>::Type;

template <typename T>
struct RemoveRvalueRef_ {
  using Type = T;
};
template <typename T>
struct RemoveRvalueRef_<T&&> {
  using Type = T;
};
template <typename T>
using RemoveRvalueRef = RemoveRvalueRef_<T>::Type;

enum class JsgKind { RESOURCE, STRUCT, EXTENSION };

template <typename T>
struct LiftKj_ {
  template <typename Info, typename Func, typename Ret = void>
  static Ret apply(const Info& info, Func&& func) {
    constexpr bool isFastApi = kj::isSameType<v8::Isolate*, Info>();
    v8::Isolate* isolate;
    if constexpr (isFastApi) {
      isolate = info;
    } else {
      isolate = info.GetIsolate();
    }

    // A no-scope fast callback has no HandleScope, but throwing needs one. Only on the error path.
    auto reportingError = [&](auto&& report) {
      if constexpr (isFastApi) {
        v8::HandleScope errorScope(isolate);
        report();
      } else {
        report();
      }
    };

    try {
      try {
        if constexpr (isFastApi) {
          return func();
        } else {
          if constexpr (isVoid<T>()) {
            func();
            if constexpr (!kj::canConvert<Info&, v8::PropertyCallbackInfo<void>&>() &&
                !kj::canConvert<Info&, v8::PropertyCallbackInfo<v8::Boolean>&>()) {
              // Skip `SetUndefined` for `PropertyCallbackInfo<v8::Boolean>` (the V2 native data
              // property setter signature): `ReturnValue<Boolean>::SetUndefined` does not compile
              // (its `static_assert` rejects `Boolean`), and per V8's contract leaving the return
              // value unset is interpreted as setter success.
              info.GetReturnValue().SetUndefined();
            }
          } else {
            info.GetReturnValue().Set(func());
          }
        }
      } catch (kj::Exception& exception) {
        // This throwInternalError() overload may decode a tunneled error. While constructing the
        // v8::Value representing the tunneled error, it itself may cause a JS exception to be
        // thrown. This is the reason for the nested try-catch blocks -- we need to be able to
        // swallow any JsExceptionThrown exceptions that this catch block generates.
        reportingError([&]() { throwInternalError(isolate, kj::mv(exception)); });
      }
    } catch (JsExceptionThrown&) {
      // nothing to do
    } catch (std::exception& exception) {
      reportingError([&]() { throwInternalError(isolate, exception.what()); });
    } catch (...) {
      reportingError([&]() {
        throwInternalError(
            isolate, kj::str("caught unknown exception of type: ", kj::getCaughtExceptionType()));
      });
    }

    if constexpr (isFastApi && !isVoid<Ret>()) {
      // Since we return early on fast api calls, this should never get executed
      // unless there is an error thrown from the fast api call itself.
      return Ret{};
    }
  }
};

void returnRejectedPromise(const v8::FunctionCallbackInfo<v8::Value>& info,
    v8::Local<v8::Value> exception,
    v8::TryCatch& tryCatch);

void returnRejectedPromise(const v8::PropertyCallbackInfo<v8::Value>& info,
    v8::Local<v8::Value> exception,
    v8::TryCatch& tryCatch);

template <>
struct LiftKj_<v8::Local<v8::Promise>> {
  template <typename Info, typename Func>
  static void apply(Info& info, Func&& func) {
    auto isolate = info.GetIsolate();
    if (!getCaptureThrowsAsRejections(isolate)) {
      // Capturing exceptions into rejected promises is not enabled, so fall back to the regular
      // implementation.
      LiftKj_<v8::Local<v8::Value>>::apply(info, kj::fwd<Func>(func));
      return;
    }

    // NOLINTNEXTLINE(custom-raw-v8-trycatch): only rejects the promise with what it caught.
    v8::TryCatch tryCatch(isolate);
    try {
      try {
        info.GetReturnValue().Set(func());
      } catch (kj::Exception& exception) {
        // returnRejectedPromise() may decode a tunneled error. While constructing
        // the v8::Value representing the tunneled error, it itself may cause a JS exception to be
        // thrown. This is the reason for the nested try-catch blocks -- we need to be able to
        // swallow any JsExceptionThrown exceptions that this catch block generates.
        returnRejectedPromise(info, exceptionToJs(isolate, kj::mv(exception)), tryCatch);
      }
    } catch (JsExceptionThrown&) {
      if (tryCatch.CanContinue()) {
        returnRejectedPromise(info, tryCatch.Exception(), tryCatch);
      }
      // If CanContinue() is false, then there's nothing we can do.
    } catch (std::exception& exception) {
      throwInternalError(isolate, exception.what());
    } catch (...) {
      throwInternalError(
          isolate, kj::str("caught unknown exception of type: ", kj::getCaughtExceptionType()));
    }
  }
};

// Lifts KJ code into V8 code: Catches exceptions and manages HandleScope. Converts the
// function's return value into the appropriate V8 return.
//
// liftKj() translates certain KJ exceptions thrown into JS exceptions. KJ exceptions opt into
// this behavior by suffixing their description strings with "jsg.SomeError", followed by an
// optional colon, optional whitespace, and a message which will be exposed to the user.
// In the example "jsg.SomeError", "SomeError" must be a specific recognized string:
// "RangeError", "TypeError", or "DOMException(name)", where `name` is the "error name" of the
// DOMException you wish to throw.
//
// The DOMException error name will typically be dictated by the spec governing the API you are
// implementing. While it can be any string without a closing parenthesis as far as JSG is
// concerned, it will likely be one of the ones listed here:
//
// https://heycam.github.io/webidl/#dfn-error-names-table
template <typename Info, typename Func>
void liftKj(const Info& info, Func&& func) {
  LiftKj_<decltype(func())>::apply(info, kj::fwd<Func>(func));
}

// Direct value version of liftKj for use with Fast API and other contexts where callback info isn't available
template <typename Ret, typename Func>
Ret liftKj(v8::Isolate* isolate, Func&& func) {
  return LiftKj_<decltype(func())>::template apply<v8::Isolate*, Func, Ret>(
      isolate, kj::fwd<Func>(func));
}

// Returns the data that a function or property callback was created with, given its
// `v8::FunctionCallbackInfo` or `v8::PropertyCallbackInfo`. V8 16.0.61 and later return it from
// `Data()` and deprecate `DataV2()`; before that, `Data()` returns it as a `v8::Value` and is
// itself deprecated.
template <typename Info>
inline v8::Local<v8::Data> callbackData(const Info& info) {
#if V8_MAJOR_VERSION > 16 ||                                                                       \
    (V8_MAJOR_VERSION == 16 && (V8_MINOR_VERSION > 0 || V8_BUILD_NUMBER >= 61))
  return info.Data();
#else
  return info.DataV2();
#endif
}

namespace _ {

struct NoneDetected;

template <typename Default, typename AlwaysVoid, template <typename...> class Op, class... Args>
struct Detector {
  using Type = Default;
  static constexpr bool value = false;
};

template <typename Default, template <typename...> class Op, class... Args>
struct Detector<Default, kj::VoidSfinae<Op<Args...>>, Op, Args...> {
  using Type = Op<Args...>;
  static constexpr bool value = true;
};

}  // namespace _

// A typedef for `Op<Args...>` if that template is instantiable, otherwise `Default`.
template <typename Default, template <typename...> class Op, typename... Args>
using DetectedOr = _::Detector<Default, void, Op, Args...>::Type;

// True if Op<Args...> is instantiable, false otherwise. This is basically the same as
// std::experimental::is_detected from the library fundamentals TS v2.
//   http://en.cppreference.com/w/cpp/experimental/is_detected
//
template <template <typename...> class Op, typename... Args>
constexpr bool isDetected() {
  return _::Detector<_::NoneDetected, void, Op, Args...>::value;
}
// TODO(cleanup): Should live in kj?

// SFINAE-friendly accessor for a resource type's configuration parameter.
template <typename Arg>
auto getParameterType(void (*)(Arg)) -> Arg;

// SFINAE-friendly accessor for a resource type's configuration parameter.
template <typename T>
using GetConfiguration = decltype(getParameterType(&T::jsgConfiguration));

template <typename T>
concept HasConfiguration = requires(GetConfiguration<T> arg) { T::jsgConfiguration(arg); };

inline bool isFinite(double value) {
  return !(kj::isNaN(value) || value == kj::inf() || value == -kj::inf());
}

template <typename T>
concept StrictlyBool = kj::isSameType<T, bool>();

// ======================================================================================

class Lock;

// Interface for allocating V8 external string character buffers.
class ExternalStringAllocator {
 public:
  virtual ~ExternalStringAllocator() = default;

  virtual void* allocate(size_t size) = 0;
  virtual void deallocate(void* ptr) = 0;
};

// Returns a singleton DefaultExternalStringAllocator.
kj::Own<ExternalStringAllocator> defaultExternalStringAllocator();

// Despite the name, OwnedAscii carries whatever one-byte encoding its consumer expects: the new
// module registry treats it as UTF-8 and transcodes non-ASCII text, while the legacy registry and
// newExternalOneByteString() treat it as Latin-1.
using OwnedAscii = kj::Array<const char>;
using OwnedUtf16 = kj::Array<const uint16_t>;
using StaticExternalStringSource =
    kj::OneOf<kj::ArrayPtr<const char>, kj::ArrayPtr<const uint16_t>>;
// A buffer for an external string, either borrowed from static storage or shared with V8.
using ExternalStringSource = kj::OneOf<kj::ArrayPtr<const char>,
    kj::ArrayPtr<const uint16_t>,
    kj::Arc<OwnedAscii>,
    kj::Arc<OwnedUtf16>>;

struct CodeCacheKey;
// Hashes the exact external-string representation handed to CompileModule().
CodeCacheKey codeCacheKeyForModule(const ExternalStringSource& source);
CodeCacheKey codeCacheKeyForModule(StaticExternalStringSource source);

inline kj::Arc<OwnedAscii> copyToArc(kj::ArrayPtr<const char> source) {
  return kj::arc<OwnedAscii>(kj::heapArray(source));
}

inline kj::Arc<OwnedUtf16> copyToArc(kj::ArrayPtr<const uint16_t> source) {
  return kj::arc<OwnedUtf16>(kj::heapArray(source));
}

// Creates v8 Strings from buffers not on the v8 heap. These do not copy and do not
// take ownership of the buf. The buf *must* point to a static constant with infinite
// lifetime.
//
// It is important to understand that the OneByteString variant will interpret buf as
// latin-1 rather than UTF-8, which is how KJ normally represents text. There is no
// variation of external strings that support UTF-8 encoded bytes. To represent any
// text outside of the Latin1 range, the two-byte (uint16_t) variant must be used.
//
// Note that these intentionally do not use the v8Str naming convention like the other
// string methods because it needs to be absolutely clear that these use external buffers
// that are not owned by the v8 heap.
v8::Local<v8::String> newExternalOneByteString(Lock& js, kj::ArrayPtr<const char> buf);

// Creates a V8 external string whose resource shares ownership of `buf`. The backing
// allocation remains alive until both the caller and all V8 strings release their Arcs.
v8::Local<v8::String> newExternalOneByteString(Lock& js, kj::Arc<OwnedAscii> buf);

// Creates v8 Strings from buffers not on the v8 heap. These do not copy and do not
// take ownership of the buf. The buf *must* point to a static constant with infinite
// lifetime.
//
// It is important to understand that the OneByteString variant will interpret buf as
// latin-1 rather than UTF-8, which is how KJ normally represents text. There is no
// variation of external strings that support UTF-8 encoded bytes. To represent any
// text outside of the Latin1 range, the two-byte (uint16_t) variant must be used.
//
// Note that these intentionally do not use the v8Str naming convention like the other
// string methods because it needs to be absolutely clear that these use external buffers
// that are not owned by the v8 heap.
v8::Local<v8::String> newExternalTwoByteString(Lock& js, kj::ArrayPtr<const uint16_t> buf);

// Two-byte counterpart to the owning one-byte overload above.
v8::Local<v8::String> newExternalTwoByteString(Lock& js, kj::Arc<OwnedUtf16> buf);

// Creates a one-byte or two-byte external string, depending on which buffer `buf` holds.
v8::Local<v8::String> newExternalString(Lock& js, StaticExternalStringSource buf);

// Like the overload above. An Arc buffer is shared: the V8 string takes its own reference.
v8::Local<v8::String> newExternalString(Lock& js, const ExternalStringSource& buf);

// Copies `buf` into a buffer from the isolate's ExternalStringAllocator and returns an external
// string over it. The buffer is freed when V8 disposes of the string.
v8::Local<v8::String> copyToExternalOneByteString(Lock& js, kj::ArrayPtr<const char> buf);
v8::Local<v8::String> copyToExternalTwoByteString(Lock& js, kj::ArrayPtr<const uint16_t> buf);

// Use this type to mark APIs that are not implemented. Attempts to use the API will throw an
// exception.
// - Use Unimplemented as a method parameter type or struct field type to mark that
//   parameter/field unimplemented; only the value `undefined` will be allowed.
// - Use Unimplemented as the return type of a method to mark the whole method unimplemented.
//   Have the method body simply return `Unimplemented()`.
struct Unimplemented {};
// TODO(someday): We should consider making it easier for people to probe features by doing
//   `if (obj.someMember)`. Currently this check would pass for methods and would throw an
//   exception for properties. Is it possible for us to hook into the V8 feature where there are
//   special values of `undefined` that augment the error message thrown if they are used?

// Use to mark APIs that are not just unimplemented, but that we don't plan to implement, e.g.
// standard ServiceWorker APIs that don't make sense for Workers.
using WontImplement = Unimplemented;

// ======================================================================================
// Module utilities

// Creates a mutable copy of a module namespace object for CommonJS compatibility.
// This is needed because ES module namespaces have read-only properties, but
// CommonJS require() is expected to return objects with mutable properties.
// This matches Node.js behavior when requiring an ESM module from CJS.
// See: https://github.com/cloudflare/workerd/issues/5844
JsObject createMutableModuleExports(Lock& js, JsObject moduleNamespace);

// ======================================================================================
// Node.js Compat

kj::Maybe<kj::String> checkNodeSpecifier(kj::StringPtr specifier);
bool isNodeJsCompatEnabled(jsg::Lock& js);
bool isNodeJsProcessV2Enabled(jsg::Lock& js);
bool isRequireReturnsDefaultExportEnabled(jsg::Lock& js);

// The following counter is used to track the number of times a method is called.
// This is mostly useful for validating/testing v8 fast api methods, but also for
// tracking the number of times a method is called in general.
struct CallCounter {
  // Referring to the slow method triggered at least once for a single method call.
  uint32_t slow = 0;
  // Referring to the fast method whenever V8 optimizes the method.
  // Might or might not be called depending on the method's implementation,
  // and the current limitations of v8 fast api.
  uint32_t fast = 0;

  void reset() {
    slow = 0;
    fast = 0;
  }

  bool operator==(const CallCounter& rhs) const {
    return slow == rhs.slow && fast == rhs.fast;
  }
};

inline kj::String KJ_STRINGIFY(CallCounter& counter) {
  return kj::str("(", counter.slow, ", ", counter.fast, ")");
}

static CallCounter callCounter{};

}  // namespace workerd::jsg
