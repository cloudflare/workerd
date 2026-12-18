#include <workerd/rust/cxx-integration-test/lib.rs.h>
#include <workerd/rust/cxx-integration/lib.rs.h>

#include <kj-rs/kj-rs.h>
#include <rust/cxx.h>
#include <signal.h>
#include <stdlib.h>

#include <kj/async.h>
#include <kj/test.h>

using namespace kj_rs;

// Test generic rust/c++ integration boundary.
// See src/rust/cxx-integration-tests for rust backend.

namespace workerd::rust {

namespace {
struct ValueCategory {};

template <typename T>
int asImpl(ValueCategory*, T&) {
  return 1;
}
template <typename T>
int asImpl(ValueCategory*, const T&) {
  return 2;
}
template <typename T>
int asImpl(ValueCategory*, T&&) {
  return 3;
}
template <typename T>
int asImpl(ValueCategory*, const T&&) {
  return 4;
}

template <typename T>
void checkAsValueCategory(T& value) {
  const T& constValue = value;
  KJ_EXPECT(value.template as<ValueCategory>() == 1);
  KJ_EXPECT(constValue.template as<ValueCategory>() == 2);
  KJ_EXPECT(kj::mv(value).template as<ValueCategory>() == 3);
  KJ_EXPECT(kj::mv(constValue).template as<ValueCategory>() == 4);
}

KJ_TEST("bridged structs and boxes support ADL conversions") {
  auto shared = rust::test::return_shared_struct();
  checkAsValueCategory(shared);
  auto box = rust::test::rust_struct_new_box("name");
  checkAsValueCategory(box);
  checkAsValueCategory(*box);
}

KJ_TEST("panic results in abort") {
  KJ_EXPECT_SIGNAL(SIGABRT, rust::cxx_integration::trigger_panic("foobar"));
}

KJ_TEST("ok Result") {
  KJ_EXPECT(42 == rust::test::result_ok());
}

KJ_TEST("err Result") {
  // if fn returns an error, it is translated into kj::Exception exception.
  try {
    rust::test::result_error();
    KJ_FAIL_REQUIRE("exception is expected");
  } catch (kj::Exception& e) {
    // this is expected
    KJ_EXPECT(e.getDescription() == "test error"_kj);
  }
}

KJ_TEST("err Result with getCaughtExceptionAsKj") {
  // if fn returns an error, it is translated into kj::Exception exception that can be accessed
  // using getCaughtExceptionAsKj as is very common in the source code.
  try {
    rust::test::result_error();
    KJ_FAIL_REQUIRE("exception is expected");
  } catch (...) {
    // this is expected
    KJ_EXPECT(kj::getCaughtExceptionAsKj().getDescription() == "test error"_kj);
  }
}

KJ_TEST("test callback") {
  rust::test::TestCallback callback = [](size_t a, size_t b) { return a + b; };
  auto result = rust::test::call_callback(callback, 40, 2);
  KJ_EXPECT(result == 42);
}

KJ_TEST("test crashing callback") {
  rust::test::TestCallback callback = [](size_t a, size_t b) -> size_t {
    KJ_FAIL_REQUIRE("expected to crash");
  };
  // std::terminate is called when c++ throws fatal except
  KJ_EXPECT_SIGNAL(SIGABRT, rust::test::call_callback(callback, 40, 2));
}

KJ_TEST("test recoverable exception callback") {
  rust::test::TestCallback callback = [](size_t a, size_t b) -> size_t {
    kj::throwExceptionUnlessUnwinding(KJ_EXCEPTION(DISCONNECTED, "Premature EOF."));
    KJ_UNREACHABLE;
  };
  // std::terminate is called when c++ throws unhandled recoverable exception
  KJ_EXPECT_SIGNAL(SIGABRT, rust::test::call_callback(callback, 40, 2));
}

KJ_TEST("shared structure") {
  {
    // rust structure arguments are passed by-value in c++
    const auto s = rust::test::SharedStruct{.a = 20, .b = 22};
    KJ_EXPECT(42 == rust::test::pass_shared_struct(s));
  }

  {
    // rust structure return values are return by-value in c++
    const auto s = rust::test::return_shared_struct();
    KJ_EXPECT(13 == s.a);
    KJ_EXPECT(29 == s.b);
  }

  {
    // rust reference looks like const reference to c++;
    const auto s = rust::test::SharedStruct{.a = 20, .b = 22};
    KJ_EXPECT(42 == rust::test::pass_shared_struct_as_ref(s));
  }

  {
    // rust mutable reference looks like reference to c++
    auto s = rust::test::SharedStruct{.a = 10, .b = 32};
    rust::test::pass_shared_struct_as_mut_ref(s);
    KJ_EXPECT(s.a == 42);
    KJ_EXPECT(s.b == 0);
  }

  {
    // rust const pointer looks like const pointer to c++
    const auto s = rust::test::SharedStruct{.a = 20, .b = 22};
    KJ_EXPECT(42 == rust::test::pass_shared_struct_as_const_ptr(&s));
  }

  {
    // rust mut pointer looks like pointer to c++
    auto s = rust::test::SharedStruct{.a = 10, .b = 32};
    rust::test::pass_shared_struct_as_mut_ptr(&s);
    KJ_EXPECT(s.a == 0);
    KJ_EXPECT(s.b == 0);
  }

  {
    // rust Box<T> type is represented as special ::rust::Box<T> c++ type
    // there are many ways to create a Box

    {
      // box can be created by copying the value
      auto box = ::rust::Box<rust::test::SharedStruct>(rust::test::SharedStruct{.a = 3, .b = 39});
      // box is consumed by the call as expected
      KJ_EXPECT(42 == rust::test::pass_shared_struct_as_box(kj::mv(box)));
    }

    {
      // box can be created by moving the value
      auto s = rust::test::SharedStruct{.a = 3, .b = 39};
      auto box = ::rust::Box<rust::test::SharedStruct>(kj::mv(s));
      KJ_EXPECT(42 == rust::test::pass_shared_struct_as_box(kj::mv(box)));
    }

    {
      // box can be created from raw pointer.
      // Memory needs to be allocated using malloc, since rust doesn't have
      // access to delete.
      auto mem = malloc(sizeof(rust::test::SharedStruct));
      auto s = new (mem) rust::test::SharedStruct;
      s->a = 4;
      s->b = 38;
      auto box = ::rust::Box<rust::test::SharedStruct>::from_raw(s);
      KJ_EXPECT(42 == rust::test::pass_shared_struct_as_box(kj::mv(box)));
    }
  }

  {
    // box can be returned from rust to c++ as well
    auto box = rust::test::return_shared_struct_as_box();
    KJ_EXPECT(1 == box->a);
    KJ_EXPECT(41 == box->b);
  }
}

KJ_TEST("opaque rust type") {
  // &str is represented as a special ::rust::Str type
  // it supports variety of implicit constructors.
  auto s = rust::test::rust_struct_new_box("test_name");
  ::rust::Str name = s->get_name();

  // ::rust::Str is _not_ null-terminated so kj::StringPtr can't be created from
  // it. need to allocate to create c++-string (or use it as ArrayPtr).
  auto strName = name.as<KjCopy>();
  KJ_EXPECT("test_name"_kj == strName);

  s->set_name("another_name");
  KJ_EXPECT("another_name"_kjc == s->get_name().as<Kj>());
}

KJ_TEST("rust::String test") {
  auto s = rust::test::get_string();
  auto expected = "rust_string"_kj;
  KJ_EXPECT(expected == kj::str(s));
  KJ_EXPECT(expected == kj::toCharSequence(s));
  KJ_EXPECT(kj::hashCode(expected) == kj::hashCode(s));
}

KJ_TEST("rust::str test") {
  auto s = rust::test::get_str();
  auto expected = "rust_str"_kj;
  KJ_EXPECT(expected == kj::str(s));
  KJ_EXPECT(expected == kj::toCharSequence(s));
  KJ_EXPECT(kj::hashCode(expected) == kj::hashCode(s));
}

KJ_TEST("array/slice convertions") {
  // const arrayPtr -> const slice
  {
    kj::ArrayPtr<const kj::byte> a = "foo"_kjb;
    ::rust::Slice<const kj::byte> s = a.as<Rust>();
    KJ_EXPECT(s.length() == a.size());
  }

  // mutable arrayPtr -> const slice
  {
    kj::Array<kj::byte> a = kj::heapArray<kj::byte>(20);
    kj::ArrayPtr<kj::byte> p = a.asPtr();
    ::rust::Slice<const kj::byte> s = p.as<Rust>();
    KJ_EXPECT(s.length() == a.size());
  }

  // mutable arrayPtr -> mutable slice
  {
    kj::Array<kj::byte> a = kj::heapArray<kj::byte>(20);
    ::rust::Slice<kj::byte> s = a.asPtr().as<RustMutable>();
    KJ_EXPECT(s.length() == a.size());
  }

  // const array -> const slice
  {
    kj::Array<const kj::byte> a = kj::heapArray<kj::byte>(20);
    ::rust::Slice<const kj::byte> s = a.as<Rust>();
    KJ_EXPECT(s.length() == a.size());
  }

  // mutable array -> const slice
  {
    kj::Array<kj::byte> a = kj::heapArray<kj::byte>(20);
    ::rust::Slice<const kj::byte> s = a.as<Rust>();
    KJ_EXPECT(s.length() == a.size());
  }

  // mutable array -> mutable slice
  {
    kj::Array<kj::byte> a = kj::heapArray<kj::byte>(20);
    ::rust::Slice<kj::byte> s = a.as<RustMutable>();
    KJ_EXPECT(s.length() == a.size());
  }
}

}  // namespace

}  // namespace workerd::rust
