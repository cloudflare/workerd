// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "cpp-interop.h"

#include <workerd/rust/jsg-test/cpp_interop.rs.h>

namespace workerd::cpp_interop_test {

namespace {
uint32_t holdersDestroyed = 0;
thread_local uint32_t holdersDestroyedOnThisThread = 0;
thread_local uint32_t holdersDestroyedOnThisThreadInAnIsolate = 0;
}  // namespace

kj::Maybe<bool> HostTag::isInstance(v8::Isolate* isolate, jsg_cpp::Local value) {
  return ::workerd::rust::jsg_test::host_is(isolate, value);
}

kj::String TestCppGreeter::greet(::workerd::jsg::Lock& js, kj::String name) {
  return kj::str(greeting, ", ", name);
}

void TestCppGreeter::failWithTypeError() {
  JSG_FAIL_REQUIRE(TypeError, "thrown by C++ as a kj::Exception");
}

void TestCppGreeter::failWithQuotaExceededError() {
  JSG_FAIL_REQUIRE(DOMQuotaExceededError, "thrown by C++ as a kj::Exception");
}

void TestCppGreeter::failWithDomSyntaxError() {
  JSG_FAIL_REQUIRE(DOMSyntaxError, "thrown by C++ as a kj::Exception");
}

void TestCppGreeter::failWithJsError(::workerd::jsg::Lock& js) {
  js.throwException(js.rangeError("thrown by C++ as a JavaScript exception"));
}

TestCppHolder::~TestCppHolder() noexcept(false) {
  ++holdersDestroyed;
  ++holdersDestroyedOnThisThread;
  if (v8::Isolate::TryGetCurrent() != nullptr) {
    ++holdersDestroyedOnThisThreadInAnIsolate;
  }
}

::workerd::jsg::Optional<HostRef> TestCppHolder::getHeld(::workerd::jsg::Lock& js) {
  return held.map([&](HostRef& host) { return host.addRef(js); });
}

kj::String TestCppHolder::describeHeld(::workerd::jsg::Lock& js) {
  auto& host = JSG_REQUIRE_NONNULL(held, Error, "nothing is held");
  v8::Local<v8::Value> description;
  if (!::workerd::rust::jsg::maybe_local_from_ffi<v8::Value>(
          ::workerd::rust::jsg_test::host_describe(js.v8Isolate, host.toFfi(js)))
           .ToLocal(&description)) {
    throw ::workerd::jsg::JsExceptionThrown();
  }
  return js.toString(description);
}

kj::StringPtr TestCppHolder::which(kj::OneOf<HostRef, ::workerd::jsg::Ref<TestCppGreeter>> value) {
  KJ_SWITCH_ONEOF(value) {
    KJ_CASE_ONEOF(host, HostRef) {
      return "Host"_kj;
    }
    KJ_CASE_ONEOF(greeter, ::workerd::jsg::Ref<TestCppGreeter>) {
      return "TestCppGreeter"_kj;
    }
  }
  KJ_UNREACHABLE;
}

void TestCppFinisher::serialize(::workerd::jsg::Lock& js, ::workerd::jsg::Serializer& serializer) {
  serializer.write(js, value.getHandle(js));
}

::workerd::jsg::Ref<TestCppFinisher> TestCppFinisher::deserialize(
    ::workerd::jsg::Lock& js, SerializationTag tag, ::workerd::jsg::Deserializer& deserializer) {
  auto value = deserializer.readValue(js);
  deserializer.afterRead([value = ::workerd::jsg::JsRef<::workerd::jsg::JsValue>(js, value)](
                             ::workerd::jsg::Lock& js) {
    auto afterRead = js.global().get(js, "afterRead"_kj);
    KJ_ASSERT_NONNULL(afterRead.tryCast<::workerd::jsg::JsFunction>())
        .callNoReceiver(js, value.getHandle(js));
  });
  return js.alloc<TestCppFinisher>(::workerd::jsg::JsRef<::workerd::jsg::JsValue>(js, value));
}

::workerd::jsg::JsObject TestCppGetter::deserialize(
    ::workerd::jsg::Lock& js, SerializationTag tag, ::workerd::jsg::Deserializer& deserializer) {
  v8::Local<v8::Object> object = js.obj();
  v8::Local<v8::Function> getter = KJ_ASSERT_NONNULL(
      js.global().get(js, "probeGetter"_kj).tryCast<::workerd::jsg::JsFunction>());
  v8::Local<v8::String> name = js.strIntern("probe"_kj);
  object->SetAccessorProperty(name, getter);
  return ::workerd::jsg::JsObject(object);
}

::workerd::jsg::Ref<TestCppGreeter> ParityCppProbe::newGreeter(
    ::workerd::jsg::Lock& js, kj::String greeting) {
  return js.alloc<TestCppGreeter>(kj::mv(greeting));
}

::workerd::jsg::JsValue ParityCppProbe::callFunction(::workerd::jsg::Lock& js,
    ::workerd::jsg::Function<::workerd::jsg::JsRef<::workerd::jsg::JsValue>()> function) {
  return function(js).getHandle(js);
}

::workerd::jsg::JsValue ParityCppProbe::callField(
    ::workerd::jsg::Lock& js, ParityCallbackHolder holder) {
  return holder.callback(js).getHandle(js);
}

namespace {
using ::workerd::jsg::JsArray;
using ::workerd::jsg::JsValue;

JsArray pick(::workerd::jsg::Lock& js, kj::StringPtr variant, JsValue payload) {
  return js.arr(js.str(variant), payload);
}

JsValue stringsToJs(::workerd::jsg::Lock& js, kj::ArrayPtr<kj::String> strings) {
  return js.arr(strings, [](::workerd::jsg::Lock& js, const kj::String& s) { return js.str(s); });
}
}  // namespace

JsArray ParityCppProbe::pickStringNumberBoolean(
    ::workerd::jsg::Lock& js, kj::OneOf<kj::String, double, bool> value) {
  KJ_SWITCH_ONEOF(value) {
    KJ_CASE_ONEOF(s, kj::String) {
      return pick(js, "string"_kj, js.str(s));
    }
    KJ_CASE_ONEOF(n, double) {
      return pick(js, "number"_kj, js.num(n));
    }
    KJ_CASE_ONEOF(b, bool) {
      return pick(js, "boolean"_kj, js.boolean(b));
    }
  }
  KJ_UNREACHABLE;
}

JsArray ParityCppProbe::pickNumberBoolean(::workerd::jsg::Lock& js, kj::OneOf<double, bool> value) {
  KJ_SWITCH_ONEOF(value) {
    KJ_CASE_ONEOF(n, double) {
      return pick(js, "number"_kj, js.num(n));
    }
    KJ_CASE_ONEOF(b, bool) {
      return pick(js, "boolean"_kj, js.boolean(b));
    }
  }
  KJ_UNREACHABLE;
}

JsArray ParityCppProbe::pickGreeterOrString(
    ::workerd::jsg::Lock& js, kj::OneOf<::workerd::jsg::Ref<TestCppGreeter>, kj::String> value) {
  KJ_SWITCH_ONEOF(value) {
    KJ_CASE_ONEOF(greeter, ::workerd::jsg::Ref<TestCppGreeter>) {
      auto& handler =
          KJ_ASSERT_NONNULL(js.tryGetTypeHandler<::workerd::jsg::Ref<TestCppGreeter>>());
      return pick(js, "resource"_kj, JsValue(handler.wrap(js, kj::mv(greeter))));
    }
    KJ_CASE_ONEOF(s, kj::String) {
      return pick(js, "string"_kj, js.str(s));
    }
  }
  KJ_UNREACHABLE;
}

JsArray ParityCppProbe::pickHostOrString(
    ::workerd::jsg::Lock& js, kj::OneOf<HostRef, kj::String> value) {
  KJ_SWITCH_ONEOF(value) {
    KJ_CASE_ONEOF(host, HostRef) {
      return pick(js, "resource"_kj,
          JsValue(::workerd::rust::jsg::local_from_ffi<v8::Value>(host.toFfi(js))));
    }
    KJ_CASE_ONEOF(s, kj::String) {
      return pick(js, "string"_kj, js.str(s));
    }
  }
  KJ_UNREACHABLE;
}

JsArray ParityCppProbe::pickStructOrString(
    ::workerd::jsg::Lock& js, kj::OneOf<ParityName, kj::String> value) {
  KJ_SWITCH_ONEOF(value) {
    KJ_CASE_ONEOF(name, ParityName) {
      KJ_IF_SOME(n, name.name) {
        return pick(js, "struct"_kj, js.str(n));
      }
      return pick(js, "struct"_kj, js.undefined());
    }
    KJ_CASE_ONEOF(s, kj::String) {
      return pick(js, "string"_kj, js.str(s));
    }
  }
  KJ_UNREACHABLE;
}

JsArray ParityCppProbe::pickArrayOrString(
    ::workerd::jsg::Lock& js, kj::OneOf<kj::Array<kj::String>, kj::String> value) {
  KJ_SWITCH_ONEOF(value) {
    KJ_CASE_ONEOF(strings, kj::Array<kj::String>) {
      return pick(js, "array"_kj, stringsToJs(js, strings));
    }
    KJ_CASE_ONEOF(s, kj::String) {
      return pick(js, "string"_kj, js.str(s));
    }
  }
  KJ_UNREACHABLE;
}

JsArray ParityCppProbe::pickBytesOrString(
    ::workerd::jsg::Lock& js, kj::OneOf<kj::Array<kj::byte>, kj::String> value) {
  KJ_SWITCH_ONEOF(value) {
    KJ_CASE_ONEOF(bytes, kj::Array<kj::byte>) {
      return pick(js, "bytes"_kj,
          js.arr(bytes.asPtr(), [](::workerd::jsg::Lock& js, kj::byte b) { return js.num(b); }));
    }
    KJ_CASE_ONEOF(s, kj::String) {
      return pick(js, "string"_kj, js.str(s));
    }
  }
  KJ_UNREACHABLE;
}

uint32_t holdersDestroyedForTest() {
  return holdersDestroyed;
}

uint32_t holdersDestroyedOnThisThreadForTest() {
  return holdersDestroyedOnThisThread;
}

uint32_t holdersDestroyedOnThisThreadInAnIsolateForTest() {
  return holdersDestroyedOnThisThreadInAnIsolate;
}

}  // namespace workerd::cpp_interop_test

namespace workerd::rust::jsg_test {

using ::workerd::cpp_interop_test::HostRef;

namespace {
bool inRequest = false;

// Wraps a new C++ resource, as C++ code returns one to JavaScript.
template <typename T>
jsg_cpp::MaybeLocal wrapNew(v8::Isolate* isolate, ::workerd::jsg::Ref<T> value) {
  return jsg_cpp::cppRefWrap<T>(isolate, jsg_cpp::CppRef(kj::mv(value)));
}
}  // namespace

kj::Maybe<kj::Own<jsg_cpp::CppRef>> test_cpp_greeter_try_unwrap(
    v8::Isolate* isolate, jsg_cpp::Local value) {
  return jsg_cpp::cppRefTryUnwrap<TestCppGreeter>(isolate, kj::mv(value));
}

jsg_cpp::MaybeLocal test_cpp_greeter_wrap(v8::Isolate* isolate, const jsg_cpp::CppRef& ref) {
  return jsg_cpp::cppRefWrap<TestCppGreeter>(isolate, ref);
}

kj::Maybe<kj::Own<jsg_cpp::CppRef>> test_cpp_base_try_unwrap(
    v8::Isolate* isolate, jsg_cpp::Local value) {
  return jsg_cpp::cppRefTryUnwrap<TestCppBase>(isolate, kj::mv(value));
}

jsg_cpp::MaybeLocal test_cpp_base_wrap(v8::Isolate* isolate, const jsg_cpp::CppRef& ref) {
  return jsg_cpp::cppRefWrap<TestCppBase>(isolate, ref);
}

kj::Maybe<kj::Own<jsg_cpp::CppRef>> test_cpp_holder_try_unwrap(
    v8::Isolate* isolate, jsg_cpp::Local value) {
  return jsg_cpp::cppRefTryUnwrap<TestCppHolder>(isolate, kj::mv(value));
}

jsg_cpp::MaybeLocal test_cpp_holder_wrap(v8::Isolate* isolate, const jsg_cpp::CppRef& ref) {
  return jsg_cpp::cppRefWrap<TestCppHolder>(isolate, ref);
}

// Rust's `&T` of an opaque type is interior-mutable, so the shims may call non-const methods.
bool test_cpp_greeter_greet(
    v8::Isolate* isolate, const TestCppGreeter& greeter, ::rust::Str name, ::rust::String& result) {
  return jsg_cpp::callCpp(isolate, [&](::workerd::jsg::Lock& js) {
    auto greeting = const_cast<TestCppGreeter&>(greeter).greet(js, kj::str(name));
    result = ::rust::String(greeting.cStr(), greeting.size());
  });
}

bool test_cpp_greeter_fail_with_type_error(v8::Isolate* isolate, const TestCppGreeter& greeter) {
  return jsg_cpp::callCpp(isolate,
      [&](::workerd::jsg::Lock&) { const_cast<TestCppGreeter&>(greeter).failWithTypeError(); });
}

bool test_cpp_greeter_fail_with_js_error(v8::Isolate* isolate, const TestCppGreeter& greeter) {
  return jsg_cpp::callCpp(isolate,
      [&](::workerd::jsg::Lock& js) { const_cast<TestCppGreeter&>(greeter).failWithJsError(js); });
}

bool test_cpp_greeter_fail_with_quota_exceeded_error(
    v8::Isolate* isolate, const TestCppGreeter& greeter) {
  return jsg_cpp::callCpp(isolate, [&](::workerd::jsg::Lock&) {
    const_cast<TestCppGreeter&>(greeter).failWithQuotaExceededError();
  });
}

bool test_cpp_greeter_fail_with_dom_syntax_error(
    v8::Isolate* isolate, const TestCppGreeter& greeter) {
  return jsg_cpp::callCpp(isolate, [&](::workerd::jsg::Lock&) {
    const_cast<TestCppGreeter&>(greeter).failWithDomSyntaxError();
  });
}

bool test_cpp_base_kind(v8::Isolate* isolate, const TestCppBase& base, ::rust::String& result) {
  return jsg_cpp::callCpp(isolate, [&](::workerd::jsg::Lock&) {
    auto kind = const_cast<TestCppBase&>(base).kind();
    result = ::rust::String(kind.begin(), kind.size());
  });
}

bool test_cpp_current_base(v8::Isolate* isolate, kj::Maybe<kj::Own<jsg_cpp::CppRef>>& result) {
  return jsg_cpp::callCppForRef<TestCppBase>(isolate, result,
      [](::workerd::jsg::Lock& js) -> ::workerd::jsg::Optional<::workerd::jsg::Ref<TestCppBase>> {
    if (!inRequest) return kj::none;
    return ::workerd::jsg::Ref<TestCppBase>(js.alloc<TestCppDerived>());
  });
}

bool test_cpp_holder_new_unwrapped(
    v8::Isolate* isolate, kj::Maybe<kj::Own<jsg_cpp::CppRef>>& result) {
  return jsg_cpp::callCppForRef<TestCppHolder>(isolate, result,
      [](::workerd::jsg::Lock& js) -> ::workerd::jsg::Optional<::workerd::jsg::Ref<TestCppHolder>> {
    return js.alloc<TestCppHolder>();
  });
}

void test_cpp_set_in_request(bool value) {
  inRequest = value;
}

uint32_t test_cpp_holders_destroyed() {
  return ::workerd::cpp_interop_test::holdersDestroyedForTest();
}

uint32_t test_cpp_holders_destroyed_on_this_thread() {
  return ::workerd::cpp_interop_test::holdersDestroyedOnThisThreadForTest();
}

uint32_t test_cpp_holders_destroyed_on_this_thread_in_an_isolate() {
  return ::workerd::cpp_interop_test::holdersDestroyedOnThisThreadInAnIsolateForTest();
}

jsg_cpp::MaybeLocal test_cpp_greeter_new(v8::Isolate* isolate, ::rust::Str greeting) {
  auto& js = ::workerd::jsg::Lock::from(isolate);
  return wrapNew(isolate, js.alloc<TestCppGreeter>(kj::str(greeting)));
}

jsg_cpp::MaybeLocal test_cpp_derived_new(v8::Isolate* isolate) {
  auto& js = ::workerd::jsg::Lock::from(isolate);
  return wrapNew(isolate, js.alloc<TestCppDerived>());
}

jsg_cpp::MaybeLocal test_cpp_holder_new(v8::Isolate* isolate) {
  auto& js = ::workerd::jsg::Lock::from(isolate);
  return wrapNew(isolate, js.alloc<TestCppHolder>());
}

jsg_cpp::MaybeLocal test_cpp_finisher_new(v8::Isolate* isolate, jsg_cpp::Local value) {
  auto& js = ::workerd::jsg::Lock::from(isolate);
  auto handle =
      ::workerd::jsg::JsValue(::workerd::rust::jsg::local_from_ffi<v8::Value>(kj::mv(value)));
  return wrapNew(isolate,
      js.alloc<TestCppFinisher>(::workerd::jsg::JsRef<::workerd::jsg::JsValue>(js, handle)));
}

jsg_cpp::MaybeLocal test_cpp_parity_probe_new(v8::Isolate* isolate) {
  auto& js = ::workerd::jsg::Lock::from(isolate);
  return wrapNew(isolate, js.alloc<ParityCppProbe>());
}

jsg_cpp::MaybeLocal test_cpp_holder_new_holding_host(v8::Isolate* isolate, ::rust::Str label) {
  v8::MaybeLocal<v8::Value> result;
  jsg_cpp::callCpp(isolate, [&](::workerd::jsg::Lock& js) {
    auto host = HostRef::fromFfi(js, host_new(isolate, label));
    auto holder = js.alloc<TestCppHolder>();
    holder->hold(kj::mv(host));
    auto& handler = KJ_ASSERT_NONNULL(js.tryGetTypeHandler<::workerd::jsg::Ref<TestCppHolder>>());
    result = handler.wrap(js, kj::mv(holder));
  });
  return ::workerd::rust::jsg::maybe_local_to_ffi(result);
}

}  // namespace workerd::rust::jsg_test
