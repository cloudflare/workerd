// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Positive fixtures for workerd-ctor-initializer-this-capture: each line
// marked CHECK-MATCH must produce one diagnostic, and no other line may. See
// clang-tidy-test.sh.

#include <coroutine>

namespace fixtures {

// Type-erased stand-in for kj::Function: stores a callable.
class Callback {
 public:
  template <typename F>
  Callback(F&& f) {}  // NOLINT(google-explicit-constructor)
  Callback(const Callback&) = default;
};

class Promise {
 public:
  template <typename F>
  Promise then(F&& f) {
    return *this;
  }
};

Promise start();

// Coroutine type that starts running immediately, like kj::Promise.
struct Task {
  struct promise_type {
    Task get_return_object();
    std::suspend_never initial_suspend() noexcept;
    std::suspend_never final_suspend() noexcept;
    void return_void();
    void unhandled_exception();
  };
};

template <typename F>
Callback wrap(F&& f) {
  return Callback(static_cast<F&&>(f));
}

class Base {
 public:
  explicit Base(Callback callback): callback(callback) {}

 private:
  Callback callback;
};

class Widget: public Base {
 public:
  // Case P1: explicit `this` capture.
  explicit Widget(int)
      : Base([] {}),
        onEvent([this]() { handle(); }),  // CHECK-MATCH: 'onEvent' captures 'this'
        task(start()),
        value(0) {}

  // Case P2: `*this` copies the partially constructed object.
  explicit Widget(long)
      : Base([] {}),
        onEvent([*this]() mutable { handle(); }),  // CHECK-MATCH: 'onEvent' captures 'this'
        task(start()),
        value(0) {}

  // Case P3: implicit capture through `[&]`.
  explicit Widget(short)
      : Base([] {}),
        onEvent([&]() { handle(); }),  // CHECK-MATCH: 'onEvent' implicitly captures 'this'
        task(start()),
        value(0) {}

  // Case P4: implicit capture through `[=]`.
  explicit Widget(char)
      : Base([] {}),
        onEvent([=]() { handle(); }),  // CHECK-MATCH: 'onEvent' implicitly captures 'this'
        task(start()),
        value(0) {}

  // Case P5: base-class initializer.
  explicit Widget(float)
      : Base([this]() { handle(); }),  // CHECK-MATCH: 'Base' captures 'this'
        onEvent([] {}),
        task(start()),
        value(0) {}

  // Case P6: delegating initializer.
  explicit Widget(double)
      : Widget(wrap([this]() { handle(); })) {}  // CHECK-MATCH: 'Widget' captures 'this'

  // Case P7: init-capture of `this`.
  explicit Widget(unsigned)
      : Base([] {}),
        onEvent([self = this]() { self->handle(); }),  // CHECK-MATCH: 'onEvent' captures 'this'
        task(start()),
        value(0) {}

  // Case P8: init-capture of a reference to `*this`.
  explicit Widget(unsigned long)
      : Base([] {}),
        onEvent([&self = *this]() { self.handle(); }),  // CHECK-MATCH: 'onEvent' captures 'this'
        task(start()),
        value(0) {}

  // Case P9: lambda passed to a continuation inside a larger expression.
  explicit Widget(unsigned short)
      : Base([] {}),
        onEvent([] {}),
        task(start().then([this]() { handle(); })),  // CHECK-MATCH: 'task' captures 'this'
        value(0) {}

  // Case P10: lambda that escapes from an immediately invoked lambda.
  explicit Widget(unsigned char)
      : Base([] {}),
        onEvent([&]() {
          return wrap([this]() { handle(); });  // CHECK-MATCH: 'onEvent' captures 'this'
        }()),
        task(start()),
        value(0) {}

  // Case P11: lambda created by an init-capture of a lambda that does not
  // itself capture `this`.
  explicit Widget(bool)
      : Base([] {}),
        onEvent(
            [inner = wrap([this]() { handle(); })]() {}),  // CHECK-MATCH: 'onEvent' captures 'this'
        task(start()),
        value(0) {}

  // Case P12: explicit `this` alongside a capture default.
  Widget(int, int)
      : Base([] {}),
        onEvent([&, this]() { handle(); }),  // CHECK-MATCH: 'onEvent' captures 'this'
        task(start()),
        value(0) {}

  // Case P16: an immediately invoked lambda that copies the object.
  Widget(int, long)
      : Base([] {}),
        onEvent([] {}),
        task(start()),
        value([*this]() { return value; }()) {}  // CHECK-MATCH: 'value' captures 'this'

  // Case P17: same, through an init-capture.
  Widget(int, short)
      : Base([] {}),
        onEvent([] {}),
        task(start()),
        value([self = *this]() { return self.value; }()) {}  // CHECK-MATCH: 'value' captures 'this'

  // Case P18: an immediately invoked lambda is reported at the capture that copies the object, not
  // at an earlier harmless one.
  Widget(int, char)
      : Base([] {}),
        onEvent([] {}),
        task(start()),
        value([ptr = this,
                  copy = *this  // CHECK-MATCH: 'value' captures 'this'
  ]() { return ptr->value + copy.value; }()) {}

  // Case P19: an immediately invoked coroutine lambda can outlive the initializer.
  Widget(int, bool)
      : Base([] {}),
        onEvent([this]() -> Task {  // CHECK-MATCH: 'onEvent' captures 'this'
          co_await std::suspend_always{};
          handle();
        }()),
        task(start()),
        value(0) {}

  // Case P20: a lambda in the arguments of an immediately invoked lambda.
  Widget(int, float)
      : Base([] {}),
        onEvent([](Callback c) { return c; }(
                    wrap([this]() { handle(); }))),  // CHECK-MATCH: 'onEvent' captures 'this'
        task(start()),
        value(0) {}

  // Case P21: a lambda created by an init-capture of a lambda that captures `this` itself.
  Widget(int, double)
      : Base([] {}),
        onEvent([this,                                    // CHECK-MATCH: 'onEvent' captures 'this'
                    inner = wrap([this]() { handle(); })  // CHECK-MATCH: 'onEvent' captures 'this'
  ]() { handle(); }),
        task(start()),
        value(0) {}

  void handle() {}

 private:
  explicit Widget(Callback callback): Base(callback), onEvent(callback), task(start()), value(0) {}

  Callback onEvent;
  Promise task;
  int value;
};

// Case P13: constructor defined out of line.
class OutOfLine {
 public:
  OutOfLine();
  void handle() {}

 private:
  Callback onEvent;
};

OutOfLine::OutOfLine()
    : onEvent([this]() { handle(); }) {}  // CHECK-MATCH: 'onEvent' captures 'this'

// Case P14: class template, reported once despite two instantiations.
template <typename T>
class Holder {
 public:
  Holder(): onEvent([this]() { handle(); }) {}  // CHECK-MATCH: 'onEvent' captures 'this'
  void handle() {}

 private:
  Callback onEvent;
};

// Case P15: class template whose capture default captures `this` only through
// a dependent member access.
template <typename T>
class DependentHolder {
 public:
  DependentHolder()
      : onEvent([&]() { value.handle(); }) {}  // CHECK-MATCH: 'onEvent' implicitly captures 'this'

 private:
  T value;
  Callback onEvent;
};

// Case P22: dependent base class, reported once and named as written despite two instantiations.
template <typename T>
class DependentBase {
 public:
  explicit DependentBase(Callback callback) {}
};

template <typename T>
class Derived: public DependentBase<T> {
 public:
  Derived()
      : DependentBase<T>(
            [this]() { handle(); }),  // CHECK-MATCH: 'DependentBase<T>' captures 'this'
        value(0) {}
  void handle() {}

 private:
  int value;
};

// Case P23: base class spelled over several lines, named on one.
template <typename T, typename U>
class PairBase {
 public:
  explicit PairBase(Callback callback) {}
};

class MultilineBase: public PairBase<int, long> {
 public:
  // clang-format off
  MultilineBase()
      : PairBase<int,
                 long>([this]() { handle(); }) {}  // CHECK-MATCH: 'PairBase<int, long>' captures 'this'
  // clang-format on
  void handle() {}
};

struct Handler {
  void handle() {}
};

void instantiate() {
  Holder<int> a;
  Holder<long> b;
  DependentHolder<Handler> c;
  Derived<int> d;
  Derived<long> e;
}

}  // namespace fixtures
