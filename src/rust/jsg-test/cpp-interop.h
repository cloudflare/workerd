// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

// C++ JSG resources for testing the interop of `jsg_cpp` (src/rust/jsg-cpp), and the per-type and
// per-method shims through which Rust uses them (cpp_interop.rs). The harness's isolate registers
// them, with jsg_cpp::RustResourceWrapper.

#include <workerd/jsg/jsg.h>
#include <workerd/jsg/ser.h>
#include <workerd/rust/jsg-cpp/jsg-cpp.h>

#include <rust/cxx.h>

// The classes are in a namespace of their own, outside `workerd::rust`, where `jsg` names C++
// JSG, as JSG's macros expect.
namespace workerd::cpp_interop_test {

namespace jsg_cpp = ::workerd::rust::jsg_cpp;

// Stands for the Rust resource `cpp_interop::Host` in C++ JSG signatures.
struct HostTag {
  static constexpr const char* NAME = "Host";
  static kj::Maybe<bool> isInstance(v8::Isolate* isolate, jsg_cpp::Local value);
};
using HostRef = jsg_cpp::RustRef<HostTag>;

// The tags of the serializable resources below. The harness's isolate registers them all, so no two
// may be the same.
enum class SerializationTag { GETTER = 0, FINISHER = 1 };

// A C++ resource whose methods Rust calls.
class TestCppGreeter final: public jsg::Object {
 public:
  explicit TestCppGreeter(kj::String greeting): greeting(kj::mv(greeting)) {}

  kj::String greet(jsg::Lock& js, kj::String name);
  // Fails as C++ API code usually does: with a kj::Exception that JSG_REQUIRE made.
  void failWithTypeError();
  // Fails with a DOMException name that is not an ExceptionType.
  void failWithQuotaExceededError();
  // Fails with DOMException(SyntaxError), not the JavaScript SyntaxError.
  void failWithDomSyntaxError();
  // Throws a JavaScript exception, as C++ code that called into JavaScript passes one on.
  void failWithJsError(jsg::Lock& js);

  kj::StringPtr getGreeting() {
    return greeting;
  }

  JSG_RESOURCE_TYPE(TestCppGreeter) {
    JSG_METHOD(greet);
    JSG_READONLY_PROTOTYPE_PROPERTY(greeting, getGreeting);
  }

 private:
  kj::String greeting;
};

// A C++ resource with a subclass, as `CacheContext` has.
class TestCppBase: public jsg::Object {
 public:
  virtual kj::StringPtr kind() {
    return "base"_kj;
  }

  JSG_RESOURCE_TYPE(TestCppBase) {
    JSG_METHOD(kind);
  }
};

class TestCppDerived final: public TestCppBase {
 public:
  kj::StringPtr kind() override {
    return "derived"_kj;
  }
  kj::StringPtr extra() {
    return "only on the subclass"_kj;
  }

  JSG_RESOURCE_TYPE(TestCppDerived) {
    JSG_INHERIT(TestCppBase);
    JSG_METHOD(extra);
  }
};

// A C++ resource that holds, passes and type-checks a Rust resource, as C++ code does with
// `ExecutionContext`.
class TestCppHolder final: public jsg::Object {
 public:
  ~TestCppHolder() noexcept(false);

  void hold(HostRef host) {
    held = kj::mv(host);
  }
  // The held resource, the same JavaScript object `hold()` was given.
  jsg::Optional<HostRef> getHeld(jsg::Lock& js);
  // Calls a method of the held Rust resource.
  kj::String describeHeld(jsg::Lock& js);
  // A union of a Rust and a C++ resource, as `ExecutionContextOrState` is.
  kj::StringPtr which(kj::OneOf<HostRef, jsg::Ref<TestCppGreeter>> value);

  JSG_RESOURCE_TYPE(TestCppHolder) {
    JSG_METHOD(hold);
    JSG_METHOD(getHeld);
    JSG_METHOD(describeHeld);
    JSG_METHOD(which);
  }

 private:
  kj::Maybe<HostRef> held;

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(held);
  }

 public:
  void visitForMemoryInfo(jsg::MemoryTracker& tracker) const {
    KJ_IF_SOME(host, held) {
      host.trackField(tracker, "held"_kjc);
    }
  }
};

// A C++ resource that serializes the value it holds, as a workerd API object does, and whose
// deserializer passes the value to the global `afterRead` function through
// Deserializer::afterRead(), as one whose work on what it read runs JavaScript does.
class TestCppFinisher final: public jsg::Object {
 public:
  explicit TestCppFinisher(jsg::JsRef<jsg::JsValue> value): value(kj::mv(value)) {}

  JSG_RESOURCE_TYPE(TestCppFinisher) {}

  void serialize(jsg::Lock& js, jsg::Serializer& serializer);
  static jsg::Ref<TestCppFinisher> deserialize(
      jsg::Lock& js, SerializationTag tag, jsg::Deserializer& deserializer);
  JSG_SERIALIZABLE(SerializationTag::FINISHER);

 private:
  jsg::JsRef<jsg::JsValue> value;

  void visitForGc(jsg::GcVisitor& visitor) {
    visitor.visit(value);
  }
};

// A C++ resource whose deserializer returns an object with an own accessor property `probe`, whose
// getter is the global function `probeGetter`: data that V8 reads can't hold one, so a reader that
// reads the object's own properties calls JavaScript.
class TestCppGetter final: public jsg::Object {
 public:
  JSG_RESOURCE_TYPE(TestCppGetter) {}

  void serialize(jsg::Lock& js, jsg::Serializer& serializer) {}
  static jsg::JsObject deserialize(
      jsg::Lock& js, SerializationTag tag, jsg::Deserializer& deserializer);
  JSG_SERIALIZABLE(SerializationTag::GETTER);
};

// A struct a union of the parity suite holds, as `ParityName` in cpp_interop.rs.
struct ParityName {
  jsg::Optional<kj::String> name;
  JSG_STRUCT(name);
};

// A struct of the parity suite whose JavaScript field names C++ and Rust write differently, as
// `ParityFields` in cpp_interop.rs: `class` is a C++ keyword, which JSG names without its `$`.
struct ParityFields {
  jsg::Optional<kj::String> type;
  jsg::Optional<kj::String> $class;
  jsg::Optional<kj::String> two_words;
  JSG_STRUCT(type, $class, two_words);
};

// A struct of the parity suite with a function field, as `ParityCallbackHolder` in
// cpp_interop.rs.
struct ParityCallbackHolder {
  jsg::Function<jsg::JsRef<jsg::JsValue>()> callback;
  JSG_STRUCT(callback);
};

// The C++ JSG side of the parity suite (tests/parity.rs), whose methods Rust's ParityRustProbe
// mirrors. The `take` methods return what they unwrapped, so JavaScript can tell which object or
// value that was. The `pick` methods take a union and return `[variant, payload]`: the name of
// the variant that took the value, and what it holds as a JavaScript value.
class ParityCppProbe final: public jsg::Object {
 public:
  jsg::Ref<TestCppGreeter> newGreeter(jsg::Lock& js, kj::String greeting);
  jsg::Ref<TestCppGreeter> takeGreeter(jsg::Ref<TestCppGreeter> greeter) {
    return kj::mv(greeter);
  }
  HostRef takeHost(HostRef host) {
    return kj::mv(host);
  }
  kj::Array<kj::String> takeStrings(kj::Array<kj::String> values) {
    return kj::mv(values);
  }
  kj::Array<double> takeNumbers(kj::Array<double> values) {
    return kj::mv(values);
  }
  kj::String takeString(kj::String value) {
    return kj::mv(value);
  }
  jsg::USVString takeUsvString(jsg::USVString value) {
    return kj::mv(value);
  }
  ParityFields takeFields(ParityFields fields) {
    return kj::mv(fields);
  }
  // Call the function with no arguments and return what it returned.
  jsg::JsValue callFunction(jsg::Lock& js, jsg::Function<jsg::JsRef<jsg::JsValue>()> function);
  jsg::JsValue callField(jsg::Lock& js, ParityCallbackHolder holder);

  jsg::JsArray pickStringNumberBoolean(jsg::Lock& js, kj::OneOf<kj::String, double, bool> value);
  jsg::JsArray pickNumberBoolean(jsg::Lock& js, kj::OneOf<double, bool> value);
  jsg::JsArray pickGreeterOrString(
      jsg::Lock& js, kj::OneOf<jsg::Ref<TestCppGreeter>, kj::String> value);
  jsg::JsArray pickHostOrString(jsg::Lock& js, kj::OneOf<HostRef, kj::String> value);
  jsg::JsArray pickStructOrString(jsg::Lock& js, kj::OneOf<ParityName, kj::String> value);
  jsg::JsArray pickArrayOrString(jsg::Lock& js, kj::OneOf<kj::Array<kj::String>, kj::String> value);
  jsg::JsArray pickBytesOrString(jsg::Lock& js, kj::OneOf<kj::Array<kj::byte>, kj::String> value);

  JSG_RESOURCE_TYPE(ParityCppProbe) {
    JSG_METHOD(newGreeter);
    JSG_METHOD(takeGreeter);
    JSG_METHOD(takeHost);
    JSG_METHOD(takeStrings);
    JSG_METHOD(takeNumbers);
    JSG_METHOD(takeString);
    JSG_METHOD(takeUsvString);
    JSG_METHOD(takeFields);
    JSG_METHOD(callFunction);
    JSG_METHOD(callField);
    JSG_METHOD(pickStringNumberBoolean);
    JSG_METHOD(pickNumberBoolean);
    JSG_METHOD(pickGreeterOrString);
    JSG_METHOD(pickHostOrString);
    JSG_METHOD(pickStructOrString);
    JSG_METHOD(pickArrayOrString);
    JSG_METHOD(pickBytesOrString);
  }
};

// How many TestCppHolders have been destroyed.
uint32_t holdersDestroyedForTest();
// How many TestCppHolders have been destroyed on this thread, and how many of those while an
// isolate was entered, as one is under its lock and not once it is disposed.
uint32_t holdersDestroyedOnThisThreadForTest();
uint32_t holdersDestroyedOnThisThreadInAnIsolateForTest();

}  // namespace workerd::cpp_interop_test

namespace workerd::rust::jsg_test {

using ::workerd::cpp_interop_test::ParityCppProbe;
using ::workerd::cpp_interop_test::TestCppBase;
using ::workerd::cpp_interop_test::TestCppDerived;
using ::workerd::cpp_interop_test::TestCppFinisher;
using ::workerd::cpp_interop_test::TestCppGreeter;
using ::workerd::cpp_interop_test::TestCppHolder;

// Per-type shims, as a crate binding C++ resources declares them.
kj::Maybe<kj::Own<jsg_cpp::CppRef>> test_cpp_greeter_try_unwrap(
    v8::Isolate* isolate, jsg_cpp::Local value);
jsg_cpp::MaybeLocal test_cpp_greeter_wrap(v8::Isolate* isolate, const jsg_cpp::CppRef& ref);
kj::Maybe<kj::Own<jsg_cpp::CppRef>> test_cpp_base_try_unwrap(
    v8::Isolate* isolate, jsg_cpp::Local value);
jsg_cpp::MaybeLocal test_cpp_base_wrap(v8::Isolate* isolate, const jsg_cpp::CppRef& ref);
kj::Maybe<kj::Own<jsg_cpp::CppRef>> test_cpp_holder_try_unwrap(
    v8::Isolate* isolate, jsg_cpp::Local value);
jsg_cpp::MaybeLocal test_cpp_holder_wrap(v8::Isolate* isolate, const jsg_cpp::CppRef& ref);

// Per-method shims. Each returns false with an exception pending if the C++ threw.
bool test_cpp_greeter_greet(
    v8::Isolate* isolate, const TestCppGreeter& greeter, ::rust::Str name, ::rust::String& result);
bool test_cpp_greeter_fail_with_type_error(v8::Isolate* isolate, const TestCppGreeter& greeter);
bool test_cpp_greeter_fail_with_js_error(v8::Isolate* isolate, const TestCppGreeter& greeter);
bool test_cpp_greeter_fail_with_quota_exceeded_error(
    v8::Isolate* isolate, const TestCppGreeter& greeter);
bool test_cpp_greeter_fail_with_dom_syntax_error(
    v8::Isolate* isolate, const TestCppGreeter& greeter);
bool test_cpp_base_kind(v8::Isolate* isolate, const TestCppBase& base, ::rust::String& result);

// A new TestCppDerived, as its base class, during a simulated request (test_cpp_set_in_request()),
// otherwise none.
bool test_cpp_current_base(v8::Isolate* isolate, kj::Maybe<kj::Own<jsg_cpp::CppRef>>& result);
// A new TestCppHolder that has no wrapper, so its Wrappable has no isolate.
bool test_cpp_holder_new_unwrapped(
    v8::Isolate* isolate, kj::Maybe<kj::Own<jsg_cpp::CppRef>>& result);

// Test controls and constructors, called from Rust tests.
void test_cpp_set_in_request(bool inRequest);
uint32_t test_cpp_holders_destroyed();
uint32_t test_cpp_holders_destroyed_on_this_thread();
uint32_t test_cpp_holders_destroyed_on_this_thread_in_an_isolate();
jsg_cpp::MaybeLocal test_cpp_greeter_new(v8::Isolate* isolate, ::rust::Str greeting);
jsg_cpp::MaybeLocal test_cpp_derived_new(v8::Isolate* isolate);
jsg_cpp::MaybeLocal test_cpp_holder_new(v8::Isolate* isolate);
jsg_cpp::MaybeLocal test_cpp_finisher_new(v8::Isolate* isolate, jsg_cpp::Local value);
jsg_cpp::MaybeLocal test_cpp_parity_probe_new(v8::Isolate* isolate);
// Creates a Rust `Host` the way C++ creates an `ExecutionContext` for a request (through the
// crate's `extern "Rust"` constructor), checks its type, and has a new TestCppHolder hold it.
// Returns the holder's wrapper.
jsg_cpp::MaybeLocal test_cpp_holder_new_holding_host(v8::Isolate* isolate, ::rust::Str label);

}  // namespace workerd::rust::jsg_test
